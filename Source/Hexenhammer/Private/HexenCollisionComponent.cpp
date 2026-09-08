// Fill out your copyright notice in the Description page of Project Settings.


#include "HexenCollisionComponent.h"
#include "Engine/World.h"
#include "Engine/OverlapResult.h"
#include "WorldCollision.h"
#include "DrawDebugHelpers.h"
#include "Net/UnrealNetwork.h"

// Sets default values for this component's properties
UHexenCollisionComponent::UHexenCollisionComponent()
{
	// Set this component to be initialized when the game starts, and to be ticked every frame.  You can turn these features
	// off to improve performance if you don't need them.
	PrimaryComponentTick.bCanEverTick = true;
	// Ticking is expensive-ish to do for nothing (sweep or not), so most instances (body hitboxes)
	// start with tick OFF and only turn it on for the duration of an actual trace window, via
	// StartTrace()/StopTrace(). Subclasses that need to keep animating something every frame between
	// swings (see UWeaponCollisionComponent) opt back in via NeedsContinuousTick().
	PrimaryComponentTick.bStartWithTickEnabled = false;

	// Always replicated (not just in debug builds): subclasses can expose small, purely cosmetic
	// replicated properties (e.g. UWeaponCollisionComponent::DeflectionOffset) that need to
	// reach clients. The sweep/hit-detection logic itself still only ever runs server-side.
	SetIsReplicatedByDefault(true);
}

void UHexenCollisionComponent::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);
	DOREPLIFETIME(UHexenCollisionComponent, PenetrationVector);
}

void UHexenCollisionComponent::BeginPlay()
{
	Super::BeginPlay();

	// NeedsContinuousTick() runs on server AND clients (e.g. a weapon needs to animate its cosmetic
	// deflection decay everywhere it's rendered) - only the sweep/hit-detection below is server-only.
	SetComponentTickEnabled(NeedsContinuousTick());

	// This volume's world transform is downstream of a skeletal mesh's pose: a blade hangs off a hand
	// socket, a body hitbox off the skeleton directly. Component tick order is not otherwise constrained,
	// so without this we can and do tick before that pose has been evaluated - and then the sweep traces
	// last frame's segment while the blade on screen is already somewhere else.
	//
	// At 12 m/s a frame is forty centimetres. Being one frame stale means looking for the clash where the
	// blade no longer is, which is indistinguishable from the blade passing straight through.
	RefreshDrivingMesh();
	if (USkeletalMeshComponent* Mesh = DrivingMesh.Get())
	{
		AddTickPrerequisiteComponent(Mesh);
#if !UE_BUILD_SHIPPING
		// Named, not just counted. Picking the wrong mesh here is invisible from every symptom it causes -
		// it looks like bad tick ordering, or like a frozen reference frame that mysteriously refuses to
		// hold anything - so the one line that would have said which mesh was chosen is worth printing.
		UE_LOG(LogTemp, Log, TEXT("%s on %s is driven by %s on %s."),
			*GetName(), *GetNameSafe(GetOwner()), *Mesh->GetName(), *GetNameSafe(Mesh->GetOwner()));
#endif
	}
#if !UE_BUILD_SHIPPING
	else
	{
		UE_LOG(LogTemp, Warning, TEXT("%s on %s found no driving skeletal mesh - its contact may be evaluated against a stale pose."),
			*GetName(), *GetNameSafe(GetOwner()));
	}
#endif

	// CollisionObject is built and configured in OnRegister(), which has already run by now.
	if (CollisionObject)
	{
		LastTransform = CollisionObject->GetComponentTransform();

		// The entire detection mechanism, in two lines. Bound here rather than in OnRegister() so it is
		// tied to the component actually being in play - OnRegister also runs for editor preview
		// instances, which have no business raising gameplay events.
		CollisionObject->OnComponentBeginOverlap.AddDynamic(this, &UHexenCollisionComponent::HandleShapeBeginOverlap);
		CollisionObject->OnComponentEndOverlap.AddDynamic(this, &UHexenCollisionComponent::HandleShapeEndOverlap);
	}
#if !UE_BUILD_SHIPPING
	else
	{
		UE_LOG(LogTemp, Error, TEXT("%s on %s has no CollisionObject - CollisionShape is None, so this volume will never detect anything."),
			*GetName(), *GetNameSafe(GetOwner()));
	}
#endif
}

bool UHexenCollisionComponent::IsActorOnHitCooldown(AActor* Actor) const
{
	const float* CooldownEnd = HitCooldownEndTimes.Find(Actor);
	return CooldownEnd && GetWorld() && GetWorld()->GetTimeSeconds() < *CooldownEnd;
}

void UHexenCollisionComponent::StartTrace()
{
	HitCooldownEndTimes.Reset();
	bIsTracing = true;
	SetComponentTickEnabled(true);

	if (CollisionObject)
	{
		// Snap the sweep's start point to "now" so the first tick of the swing doesn't sweep across
		// whatever motion happened while tracing was off (e.g. the weapon returning to an idle pose).
		LastTransform = CollisionObject->GetComponentTransform();
	}
}

void UHexenCollisionComponent::StopTrace()
{
	bIsTracing = false;
	if (!NeedsContinuousTick())
	{
		SetComponentTickEnabled(false);
	}
}

FCollisionShape UHexenCollisionComponent::MakeSweepShape() const
{
	if (CollisionObject)
	{
		return CollisionObject->GetCollisionShape();
	}
	return FCollisionShape::MakeSphere(1.f);
}

void UHexenCollisionComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

	if (!CollisionObject)
	{
		return;
	}

	LastDeltaTime = DeltaTime;

	const FTransform CurrentTransform = CollisionObject->GetComponentTransform();
	const FVector StartLocation = LastTransform.GetLocation();
	const FVector EndLocation = CurrentTransform.GetLocation();
	const float SafeDeltaTime = FMath::Max(DeltaTime, KINDA_SMALL_NUMBER);
	LastComputedVelocity = (EndLocation - StartLocation) / SafeDeltaTime;

	// PARKED. Contact is raised by overlap events now - see HandleShapeBeginOverlap. The swept
	// mechanism below is kept whole and simply not called; un-commenting these four lines is the whole
	// of bringing it back. Read the header on RunLegacySweptDetection() first: it says what else has to
	// change alongside it (the channel response) and what symptom is worth bringing it back for.
	//if (bIsTracing && GetOwner()->HasAuthority())
	//{
	//	RunLegacySweptDetection();
	//}

#if !UE_BUILD_SHIPPING
	if (bLogTrajectory && GetOwner()->HasAuthority())
	{
		// step is the distance the volume covered since the previous tick. Compare it against the
		// capsule's own size: once one frame's step exceeds the shape, the blade can be short of a
		// target on one tick and past it on the next, and no correction that only
		// nudges the pose can keep up with that.
		const float Step = (EndLocation - StartLocation).Size();

		// Deliberately shorter than it was. The correction/source/sub-step columns described the parked
		// mechanism and would now print zeroes and "---" on every line, which is worse than absent - the
		// whole reason for this rewrite is that a log should not have to be read past what is live.
		// Step against the capsule's own size is what remains worth watching: once one tick's step
		// exceeds the shape, the blade can be short of a target on one tick and past it on the next, and
		// no overlap event will ever be raised in between.
		UE_LOG(LogTemp, Warning, TEXT("[TRAJ] t=%.3f f=%llu %s|%s pos=(%.0f,%.0f,%.0f) step=%.1fcm speed=%.1fm/s tracing=%d"),
			GetWorld()->GetTimeSeconds(),
			GFrameCounter,
			*GetNameSafe(GetOwner()),
			*GetName(),
			EndLocation.X, EndLocation.Y, EndLocation.Z,
			Step,
			LastComputedVelocity.Size() / 100.f,
			bIsTracing ? 1 : 0);
	}
#endif

	LastTransform = CurrentTransform;
}

void UHexenCollisionComponent::RunLegacySweptDetection()
{
	if (!CollisionObject || !GetWorld())
	{
		return;
	}

	// These were TickComponent's locals while this ran inline. Recomputed here rather than passed in, so
	// the parked code stays self-contained and the live tick carries nothing for its benefit.
	const FTransform CurrentTransform = CollisionObject->GetComponentTransform();
	const FVector StartLocation = LastTransform.GetLocation();
	const FVector EndLocation = CurrentTransform.GetLocation();

	// Continuous half: how deep this volume currently sits inside another.
	UpdatePenetration();

	// Discrete half: damage and deflection events.
	AActor* const Wielder = GetOwner()->GetOwner();

	FCollisionQueryParams QueryParams(SCENE_QUERY_STAT(HexenCollisionSweep), false, GetOwner());
	if (Wielder)
	{
		QueryParams.AddIgnoredActor(Wielder);
	}

	// One sweep for the whole frame is not enough at fighting speed. A blade covers 40-60cm in a
	// 33ms tick while its capsule is a couple of centimetres thick, so a single segment steps clean
	// over another blade; and UE does not interpolate rotation across a sweep either, testing the
	// entire path at the end orientation, which during a swing is tens of degrees from where the
	// blade actually was. Between them, that is why a fast strike was only ever sampled once it was
	// already 20-30cm through, or missed outright.
	//
	// Walking the frame in pieces no longer than the shape's own thickness means nothing thinner
	// than the blade can be stepped over, and slerping the rotation alongside follows the arc
	// instead of cutting the chord. The first piece to touch anything is the real moment of
	// contact: it lands inside the frame, the normal is the surface normal, and the blade has not
	// gone through yet.
	const FCollisionShape SweepShape = MakeSweepShape();
	const FVector SweepMotion = EndLocation - StartLocation;
	const float ShapeThickness = SweepShape.IsCapsule()
		? SweepShape.GetCapsuleRadius()
		: (SweepShape.IsSphere()
			? SweepShape.GetSphereRadius()
			: static_cast<float>(SweepShape.GetExtent().GetAbsMin()));
	const int32 SweepSteps = FMath::Clamp(
		FMath::CeilToInt(SweepMotion.Size() / FMath::Max(1.f, ShapeThickness)),
		1,
		FMath::Max(1, MaxSweepSubSteps));
	LastSweepSteps = SweepSteps;

	// A sub-step that only found scenery must not end the walk short of the blade, so what stops it
	// is a hit this component actually has something to say about - the same two tests the loop
	// below opens with.
	auto IsRelevantHit = [Wielder](const FHitResult& Hit)
	{
		const UHexenCollisionComponent* Other = Hit.GetComponent()
			? Cast<UHexenCollisionComponent>(Hit.GetComponent()->GetAttachParent())
			: nullptr;
		return Other != nullptr && Hit.GetActor() != nullptr
			&& !(Wielder && Hit.GetActor()->GetOwner() == Wielder);
	};

	TArray<FHitResult> Hits;
	TArray<FHitResult> StepHits;
	for (int32 Step = 0; Step < SweepSteps; ++Step)
	{
		const float StepEnd = static_cast<float>(Step + 1) / SweepSteps;

		StepHits.Reset();
		GetWorld()->SweepMultiByChannel(
			StepHits,
			StartLocation + SweepMotion * (static_cast<float>(Step) / SweepSteps),
			StartLocation + SweepMotion * StepEnd,
			FQuat::Slerp(LastTransform.GetRotation(), CurrentTransform.GetRotation(), StepEnd),
			CollisionObject->GetCollisionObjectType(),
			SweepShape,
			QueryParams);

		if (StepHits.ContainsByPredicate(IsRelevantHit))
		{
			Hits = MoveTemp(StepHits);
			break;
		}
	}

	const float Now = GetWorld()->GetTimeSeconds();
#if !UE_BUILD_SHIPPING
	if (bDrawDebugTrace && Hits.Num() > 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("[%s] sweep found %d hit(s) over %d sub-step(s), speed %.1f m/s"), *GetName(), Hits.Num(), SweepSteps, LastComputedVelocity.Size() / 100.f);
	}
#endif

	for (const FHitResult& Hit : Hits)
	{
		AActor* HitActor = Hit.GetActor();
		if (!HitActor)
		{
			continue;
		}

		// Only Hexen volumes mean anything.
		UHexenCollisionComponent* OtherHexenComp = Hit.GetComponent() ? Cast<UHexenCollisionComponent>(Hit.GetComponent()->GetAttachParent()) : nullptr;
		if (!OtherHexenComp)
		{
			continue;
		}

		// Anything else held by the same fighter - an off-hand weapon, or a duplicate left behind by
		// a double equip - shares our socket and would otherwise read as a permanent self-collision.
		if (Wielder && HitActor->GetOwner() == Wielder)
		{
			continue;
		}

		// Where the sweep says the blade was stopped, versus where the animation actually carried it
		// this frame. That difference is the correction, and unlike the MTD query above it survives a
		// fast swing: at 20 m/s the blade crosses ~35cm per frame, so it can pass clean through
		// another blade without ever being sampled overlapping it - the swept volume still catches it.
		// Kept only if it's the larger of the two, so slow resting contact (which the sweep barely
		// registers, having almost no length) still comes from the MTD result.
		//
		// Deliberately computed before the cooldown and speed gates below: those exist to stop one
		// contact from dealing damage over and over, but the constraint has to be re-evaluated every
		// single frame the blades are in the way of each other, cooldown or not.
		// bStartPenetrating means this sub-step began already inside the other shape, and then
		// Location and Time have measured nothing: the engine returns Time 0 and Location == Start,
		// so the plain difference would come out as exactly minus the distance travelled - pointing
		// back down the swing rather than out of the other blade, and carrying the length of the
		// travel rather than of the overlap. That is what used to overwrite the MTD result and send
		// the blade retreating along its own path, which the animation undid on the next frame.
		//
		// The hit is not empty, though: Normal and PenetrationDepth carry the MTD taken at the
		// sub-step's start, which is the genuine way out, and is what ResolvePenetration works from
		// as well. Discarding the whole hit instead - which this did for a while - dropped the
		// contact entirely on the one frame it mattered most. UpdatePenetration() samples the end of
		// the motion, so on the frame a fast blade leaves the far side there is no overlap left to
		// find there, and a sweep that started inside is the only remaining evidence of the bind.
		const FVector SweptCorrection = Hit.bStartPenetrating
			? FVector(Hit.Normal) * Hit.PenetrationDepth
			: FVector(Hit.Location - EndLocation);

		if (SweptCorrection.SizeSquared() > FVector(PenetrationVector).SizeSquared())
		{
			PenetrationVector = SweptCorrection;
			PenetratingAgainst = OtherHexenComp;
			LastCorrectionSource = Hit.bStartPenetrating
				? ECorrectionSource::StartPenetrating
				: ECorrectionSource::Swept;
			// The sweep reports the surface normal at the point of contact - what a reaction acts
			// along, and so what decides whether a strike is stopped or slides off.
			//
			// It comes back degenerate when the sweep began already inside the other shape, which is
			// the normal state of affairs in a sustained bind rather than an edge case. MTD knows the
			// way out of an overlap, so prefer that when it has one, and fall back on opposing our own
			// travel only when neither has anything to say.
			// A start-penetrating hit reports its own start position as the impact point - this
			// blade's own centre, not where the two blades cross. Whatever UpdatePenetration()
			// worked out this tick is a better answer than that, so fall back to the sweep's own
			// point only when there is nothing else to use.
			if (!Hit.bStartPenetrating || LastContactPoint.IsNearlyZero())
			{
				LastContactPoint = Hit.ImpactPoint;
			}

			const FVector SweptNormal(Hit.ImpactNormal);
			if (!SweptNormal.IsNearlyZero())
			{
				LastContactNormal = SweptNormal;
			}
			else if (!FVector(PenetrationVector).IsNearlyZero() && !LastContactNormal.IsNearlyZero())
			{
				// Keep whatever UpdatePenetration() already worked out this tick.
			}
			else
			{
				LastContactNormal = -LastComputedVelocity.GetSafeNormal();
			}

			// Mirror the whole contact onto the other volume. Its own queries may well have come up
			// empty - a near-stationary blade cannot see a fast one cross it - and if it stays blind
			// then only this side takes its share of the overlap and the rest is resolved by nobody,
			// which is exactly the blades ending up inside one another. The shares are meant to sum
			// to one, so both halves have to be working from the same overlap.
			OtherHexenComp->PenetrationVector = -SweptCorrection;
			OtherHexenComp->LastContactNormal = -LastContactNormal;
			OtherHexenComp->LastContactPoint = LastContactPoint;
			OtherHexenComp->PenetratingAgainst = this;
			OtherHexenComp->LastCorrectionSource = LastCorrectionSource;
			OtherHexenComp->ContactStampFrame = GFrameCounter;
			ContactStampFrame = GFrameCounter;

#if !UE_BUILD_SHIPPING
			if (bDrawDebugTrace)
			{
				// This is the number that matters: how far behind the blocking contact the animation
				// has already carried the blade, and therefore how much has to be undone somewhere.
				// Reporting the raw sweep normal alongside the one actually used: if the first is zero and
				// the second is not, the fallback above is carrying the bind, which is worth knowing.
				UE_LOG(LogTemp, Warning, TEXT("[%s] correction %.1f cm (blocked by %s) | sweptN %s | usedN %s"),
					*GetName(), SweptCorrection.Size(), *GetNameSafe(OtherHexenComp),
					*FVector(Hit.ImpactNormal).ToCompactString(), *LastContactNormal.ToCompactString());
			}
#endif
		}

		if (IsActorOnHitCooldown(HitActor))
		{
			continue;
		}

		// Speed gate: what separates a real strike from a blade simply resting against something.
		// Evaluated against the other volume's motion too, so two blades locked together and moving
		// as one aren't treated as repeatedly striking each other.
		const FVector RelativeVelocity = LastComputedVelocity - OtherHexenComp->GetLastComputedVelocity();
		if (RelativeVelocity.Size() / 100.f < MinImpactSpeed) // cm/s -> m/s
		{
#if !UE_BUILD_SHIPPING
			if (bDrawDebugTrace)
			{
				UE_LOG(LogTemp, Warning, TEXT("[%s] discarded hit on %s: %.2f m/s is below MinImpactSpeed (%.2f)"), *GetName(), *HitActor->GetName(), RelativeVelocity.Size() / 100.f, MinImpactSpeed);
			}
#endif
			continue;
		}

#if !UE_BUILD_SHIPPING
		if (bDrawDebugTrace)
		{
			UE_LOG(LogTemp, Warning, TEXT("[%s] HIT %s (component '%s', attach parent '%s')"), *GetName(), *HitActor->GetName(), *GetNameSafe(Hit.GetComponent()), *GetNameSafe(Hit.GetComponent() ? Hit.GetComponent()->GetAttachParent() : nullptr));
		}
#endif

		HitCooldownEndTimes.Add(HitActor, Now + ReHitDelay);
		OnHexenHit(Hit, LastComputedVelocity);
	}

	// Keep the cooldown map from growing over a long fight.
	for (auto It = HitCooldownEndTimes.CreateIterator(); It; ++It)
	{
		if (Now >= It.Value() || !It.Key().IsValid())
		{
			It.RemoveCurrent();
		}
	}

#if !UE_BUILD_SHIPPING
	if (bDrawDebugTrace)
	{
		// One capsule, where the blade is: yellow when clear, red the moment something is in the
		// way. Plus a sphere at where the contact is being pushed to, which is the value the IK is
		// actually chasing - if the arm is not going there, the fault is downstream of this line.
		const bool bBlocked = !FVector(PenetrationVector).IsNearlyZero();
		DrawDebugVolume(EndLocation, CurrentTransform.GetRotation(), bBlocked ? FColor::Red : FColor::Yellow);
		if (bBlocked)
		{
			DrawDebugSphere(GetWorld(), EndLocation + FVector(PenetrationVector), 8.f, 12, FColor::Cyan, false, -1.f, 0, 1.f);
		}
	}
#endif
}

void UHexenCollisionComponent::OnHexenHit(const FHitResult& Hit, const FVector& RelativeVelocity)
{
	// Base implementation is intentionally empty - subclasses (weapon vs weapon, weapon vs body) decide what a hit means.
}

namespace
{
	/**
	 * The Hexen volume a raw overlapped primitive belongs to, or null if it is not one of ours.
	 *
	 * The shape is a child component the volume builds for itself in OnRegister(), so what the engine
	 * hands back from an overlap is that child and never the volume - the same indirection the parked
	 * sweep had to undo on every FHitResult.
	 */
	UHexenCollisionComponent* GetOwningHexenVolume(const UPrimitiveComponent* Shape)
	{
		return Shape ? Cast<UHexenCollisionComponent>(Shape->GetAttachParent()) : nullptr;
	}
}

void UHexenCollisionComponent::RefreshVolumeColor()
{
#if !UE_BUILD_SHIPPING
	// A partner torn down without an EndOverlap would otherwise hold this red forever.
	for (auto It = OverlappingVolumes.CreateIterator(); It; ++It)
	{
		if (!It->IsValid())
		{
			It.RemoveCurrent();
		}
	}

	if (UShapeComponent* Shape = Cast<UShapeComponent>(CollisionObject))
	{
		const FColor Wanted = OverlappingVolumes.Num() > 0 ? ContactShapeColor : ClearShapeColor;
		if (Shape->ShapeColor != Wanted)
		{
			Shape->ShapeColor = Wanted;
			Shape->MarkRenderStateDirty();
		}
	}
#endif
}

void UHexenCollisionComponent::HandleShapeBeginOverlap(UPrimitiveComponent* OverlappedComponent, AActor* OtherActor, UPrimitiveComponent* OtherComp, int32 OtherBodyIndex, bool bFromSweep, const FHitResult& SweepResult)
{
	UHexenCollisionComponent* OtherVolume = GetOwningHexenVolume(OtherComp);
	if (!OtherVolume || !OtherActor || !GetOwner())
	{
		return;
	}

	// Anything else held by the same fighter - an off-hand weapon, or a duplicate left behind by a
	// double equip - shares our socket, and would otherwise read as a permanent self-collision that
	// never ends and so never releases the arm. Filtered before the colour too, or a fighter's own blade
	// would sit red from the moment they drew it and the view would be worthless.
	AActor* const Wielder = GetOwner()->GetOwner();
	if (Wielder && OtherActor->GetOwner() == Wielder)
	{
		return;
	}

	// Cosmetic, and deliberately ahead of the authority gate below: the colour has to be right on the
	// machine somebody is looking at, which in PIE is the client window, while the mechanism itself is
	// only ever resolved on the server.
	OverlappingVolumes.Add(OtherVolume);
	RefreshVolumeColor();

	// Overlap events fire on clients too, and letting the mechanism run there would have each machine
	// start and end its own binds off its own locally-predicted pose.
	if (!GetOwner()->HasAuthority() || !bIsTracing)
	{
		return;
	}

#if !UE_BUILD_SHIPPING
	if (bDrawDebugTrace)
	{
		UE_LOG(LogTemp, Warning, TEXT("[OVERLAP] BEGIN %s|%s <- %s|%s"),
			*GetNameSafe(GetOwner()), *GetName(), *GetNameSafe(OtherActor), *GetNameSafe(OtherVolume));
	}
#endif

	OnHexenOverlapBegin(OtherVolume, OtherComp);
}

void UHexenCollisionComponent::HandleShapeEndOverlap(UPrimitiveComponent* OverlappedComponent, AActor* OtherActor, UPrimitiveComponent* OtherComp, int32 OtherBodyIndex)
{
	UHexenCollisionComponent* OtherVolume = GetOwningHexenVolume(OtherComp);
	if (!OtherVolume || !GetOwner())
	{
		return;
	}

	OverlappingVolumes.Remove(OtherVolume);
	RefreshVolumeColor();

	// Deliberately NOT gated on bIsTracing, unlike Begin. A weapon sheathed mid-bind stops tracing, and
	// gating here would swallow the End for a Begin that was already accepted - leaving the mechanism
	// latched on with nothing to release it.
	if (!GetOwner()->HasAuthority())
	{
		return;
	}

#if !UE_BUILD_SHIPPING
	if (bDrawDebugTrace)
	{
		UE_LOG(LogTemp, Warning, TEXT("[OVERLAP] END   %s|%s <- %s|%s"),
			*GetNameSafe(GetOwner()), *GetName(), *GetNameSafe(OtherActor), *GetNameSafe(OtherVolume));
	}
#endif

	OnHexenOverlapEnd(OtherVolume, OtherComp);
}

namespace
{
	/**
	 * The line segment down the middle of a shape, in world space - for a capsule, its axis minus the
	 * hemispherical caps. Degenerates to a single point for anything else, which is the right answer
	 * for a sphere and a serviceable one for a box.
	 */
	bool GetShapeAxisSegment(const UPrimitiveComponent* Primitive, FVector& OutStart, FVector& OutEnd)
	{
		if (!Primitive)
		{
			return false;
		}

		const FVector Center = Primitive->GetComponentLocation();
		if (const UCapsuleComponent* Capsule = Cast<UCapsuleComponent>(Primitive))
		{
			const float HalfLine = FMath::Max(0.f, Capsule->GetScaledCapsuleHalfHeight() - Capsule->GetScaledCapsuleRadius());
			const FVector Axis = Primitive->GetComponentQuat().GetAxisZ();
			OutStart = Center - Axis * HalfLine;
			OutEnd = Center + Axis * HalfLine;
			return true;
		}

		OutStart = Center;
		OutEnd = Center;
		return true;
	}

	/**
	 * The same axis segment, but for a shape placed at an arbitrary transform rather than its current
	 * one, and reporting its radius alongside.
	 *
	 * Both additions exist for the same reason: to be able to ask where two shapes were at a moment
	 * inside the tick that has already finished, and how far apart their surfaces were there. The radius
	 * matters because a point half way between two spines is only on the touching surfaces when the two
	 * shapes are the same thickness.
	 */
	bool GetShapeAxisAt(const UPrimitiveComponent* Primitive, const FTransform& Xf, FVector& OutStart, FVector& OutEnd, float& OutRadius)
	{
		if (!Primitive)
		{
			return false;
		}

		const FVector Center = Xf.GetLocation();
		if (const UCapsuleComponent* Capsule = Cast<UCapsuleComponent>(Primitive))
		{
			OutRadius = Capsule->GetScaledCapsuleRadius();
			const float HalfLine = FMath::Max(0.f, Capsule->GetScaledCapsuleHalfHeight() - OutRadius);
			const FVector Axis = Xf.GetRotation().GetAxisZ();
			OutStart = Center - Axis * HalfLine;
			OutEnd = Center + Axis * HalfLine;
			return true;
		}
		if (const USphereComponent* Sphere = Cast<USphereComponent>(Primitive))
		{
			OutRadius = Sphere->GetScaledSphereRadius();
			OutStart = Center;
			OutEnd = Center;
			return true;
		}

		// A box has no spine to speak of. Treated as a point of no thickness, which is what the old code
		// did implicitly - serviceable for a body hitbox, wrong for anything that needs a real contact.
		OutRadius = 0.f;
		OutStart = Center;
		OutEnd = Center;
		return true;
	}

	/** Rigid-body interpolation between two poses of the same shape. Scale does not change within a tick. */
	FTransform BlendPose(const FTransform& From, const FTransform& To, float T)
	{
		return FTransform(
			FQuat::Slerp(From.GetRotation(), To.GetRotation(), T).GetNormalized(),
			FMath::Lerp(From.GetLocation(), To.GetLocation(), T),
			To.GetScale3D());
	}
}

bool UHexenCollisionComponent::ComputeFirstTouchPoint(const UHexenCollisionComponent* OtherVolume, const UPrimitiveComponent* OtherShape, FVector& OutWorldPoint, float& OutRewindDistance) const
{
	OutRewindDistance = 0.f;

	if (!CollisionObject || !OtherShape)
	{
		return false;
	}

	// The tick that has just finished, for both shapes. LastTransform is still the previous frame's pose
	// at the moment an overlap fires, because the collision component ticks after the mesh and it is the
	// mesh's update that raises the event - so this segment is exactly the motion that caused the touch.
	//
	// The partner's LastTransform is only stale in the same way if its own component has not ticked yet
	// this frame, and component order between two actors is not guaranteed. When it has, its rewind
	// contributes nothing and only this blade is walked back. That degrades the answer for two blades
	// closing on each other at similar speeds; it does not break it, and the fast blade is the one that
	// matters.
	const FTransform MyNow = CollisionObject->GetComponentTransform();
	const FTransform MyThen = LastTransform;
	const FTransform TheirNow = OtherShape->GetComponentTransform();
	const FTransform TheirThen = OtherVolume ? OtherVolume->GetLastTransform() : TheirNow;

	// How far apart the two surfaces are at a moment inside the tick, and where they are closest.
	//
	// The point is placed by splitting the gap between the spines in proportion to the radii, not half
	// way. Half way is only the touching surfaces when both shapes are the same thickness, and it is
	// inside both of them the moment they interpenetrate at all - which is the state every overlap event
	// is raised in.
	auto Evaluate = [&](float T, FVector& OutPoint) -> float
	{
		const FTransform MyPose = BlendPose(MyThen, MyNow, T);
		const FTransform TheirPose = BlendPose(TheirThen, TheirNow, T);

		FVector MyStart, MyEnd, TheirStart, TheirEnd;
		float MyRadius = 0.f, TheirRadius = 0.f;
		GetShapeAxisAt(CollisionObject, MyPose, MyStart, MyEnd, MyRadius);
		GetShapeAxisAt(OtherShape, TheirPose, TheirStart, TheirEnd, TheirRadius);

		FVector OnMine, OnTheirs;
		FMath::SegmentDistToSegmentSafe(MyStart, MyEnd, TheirStart, TheirEnd, OnMine, OnTheirs);

		const float Total = MyRadius + TheirRadius;
		OutPoint = Total > KINDA_SMALL_NUMBER
			? OnMine + (OnTheirs - OnMine) * (MyRadius / Total)
			: (OnMine + OnTheirs) * 0.5f;

		return FVector::Dist(OnMine, OnTheirs) - Total;
	};

	FVector PointNow;
	const float SeparationNow = Evaluate(1.f, PointNow);
	if (SeparationNow > 0.f)
	{
		// The engine says they overlap and this says they do not. A box is approximated here as a point
		// of no thickness, so a box hitbox is the usual reason. Nothing to rewind to; take the present.
		OutWorldPoint = PointNow;
		return true;
	}

	FVector PointThen;
	if (Evaluate(0.f, PointThen) <= 0.f)
	{
		// Already touching when the tick began, so the crossing is not inside this tick at all - the
		// shapes were spawned intersecting, or an earlier overlap was never ended. The start of the tick
		// is the earliest moment on record and the best answer available.
		OutWorldPoint = PointThen;
		OutRewindDistance = (PointNow - PointThen).Size();
		return true;
	}

	// Bisect for the crossing. Ten halvings resolve a 60cm tick to under a millimetre, and this runs once
	// per contact rather than once per frame, so there is no reason to be clever about it.
	float Clear = 0.f;
	float Touching = 1.f;
	FVector Point = PointNow;
	for (int32 Step = 0; Step < 10; ++Step)
	{
		const float Mid = (Clear + Touching) * 0.5f;
		FVector MidPoint;
		if (Evaluate(Mid, MidPoint) > 0.f)
		{
			Clear = Mid;
		}
		else
		{
			Touching = Mid;
			Point = MidPoint;
		}
	}

	OutWorldPoint = Point;
	// How much of the overrun the rewind undid. Large numbers here are not a fault in this function -
	// they are the tick being long enough to carry a blade that far through another one, which is the
	// thing overlap events cannot see and the parked sweep could.
	OutRewindDistance = (PointNow - Point).Size();
	return true;
}

void UHexenCollisionComponent::UpdatePenetration()
{
	// Left alone when a partner already reported this frame - see ContactStampFrame.
	if (ContactStampFrame != GFrameCounter)
	{
		PenetrationVector = FVector::ZeroVector;
		LastContactNormal = FVector::ZeroVector;
		LastContactPoint = FVector::ZeroVector;
		PenetratingAgainst = nullptr;
		LastCorrectionSource = ECorrectionSource::None;
	}

	if (!CollisionObject || !GetWorld())
	{
		return;
	}

	const FVector Position = CollisionObject->GetComponentLocation();
	const FQuat Rotation = CollisionObject->GetComponentQuat();
	const FCollisionShape Shape = MakeSweepShape();

	FCollisionQueryParams QueryParams(SCENE_QUERY_STAT(HexenPenetration), false, GetOwner());
	if (AActor* Wielder = GetOwner()->GetOwner())
	{
		QueryParams.AddIgnoredActor(Wielder);
	}

	TArray<FOverlapResult> Overlaps;
	GetWorld()->OverlapMultiByChannel(
		Overlaps,
		Position,
		Rotation,
		CollisionObject->GetCollisionObjectType(),
		Shape,
		QueryParams);

	// Several volumes can intersect us at once; the deepest one is what has to be resolved first, and
	// resolving it usually relieves the others anyway.
	float DeepestDepth = 0.f;
	for (const FOverlapResult& Overlap : Overlaps)
	{
		UPrimitiveComponent* OtherPrimitive = Overlap.GetComponent();
		if (!OtherPrimitive)
		{
			continue;
		}

		UHexenCollisionComponent* OtherHexenComp = Cast<UHexenCollisionComponent>(OtherPrimitive->GetAttachParent());
		if (!OtherHexenComp)
		{
			continue;
		}

		// Same fighter's other weapon (or a leftover duplicate) sits in the same socket and would read
		// as a permanent block against itself - see the matching filter in TickComponent.
		AActor* const Wielder = GetOwner()->GetOwner();
		if (Wielder && OtherHexenComp->GetOwner() && OtherHexenComp->GetOwner()->GetOwner() == Wielder)
		{
			continue;
		}

		// MTD: the shortest way out of this intersection. Purely a geometric query against the physics
		// scene - nothing is being simulated, the shapes are QueryOnly.
		FMTDResult MTD;
		if (OtherPrimitive->ComputePenetration(MTD, Shape, Position, Rotation) && MTD.Distance > DeepestDepth)
		{
			DeepestDepth = MTD.Distance;
			PenetrationVector = MTD.Direction * MTD.Distance;
			// MTD.Direction is the way out of the overlap, which is the contact normal.
			LastContactNormal = MTD.Direction;
			PenetratingAgainst = OtherHexenComp;
			LastCorrectionSource = ECorrectionSource::MinimumTranslation;

			// MTD reports a direction and a depth but no point, so the point has to be worked out here -
			// and it has to be, because this is the only branch a slow bind ever takes. The sweep's branch
			// in TickComponent is guarded on the swept correction being the larger of the two, and while
			// two blades rest against one another the swept segment is a centimetre against ten of
			// overlap, so it never wins and never runs. LastContactPoint was left at the zero it is
			// cleared to at the top of this function, BladeContactPoint was therefore never refreshed,
			// and the rig spent the whole bind levering against wherever the last fast clash happened to
			// leave it - or against the world origin if there had not been one yet.
			//
			// Where two crossed blades meet is the closest approach of their two axes, which is pure
			// geometry and needs no query.
			FVector MyStart, MyEnd, TheirStart, TheirEnd;
			if (GetShapeAxisSegment(CollisionObject, MyStart, MyEnd) && GetShapeAxisSegment(OtherPrimitive, TheirStart, TheirEnd))
			{
				FVector OnMine, OnTheirs;
				FMath::SegmentDistToSegmentSafe(MyStart, MyEnd, TheirStart, TheirEnd, OnMine, OnTheirs);
				LastContactPoint = (OnMine + OnTheirs) * 0.5f;
			}
			else
			{
				LastContactPoint = Position;
			}
		}
	}

#if !UE_BUILD_SHIPPING
	if (bDrawDebugTrace && DeepestDepth > 0.f)
	{
		// Note this is only the MTD figure - the sweep in TickComponent may replace it with a much
		// larger one straight after. See the "correction" log there for what actually reaches the IK.
		DrawDebugDirectionalArrow(GetWorld(), Position, Position + FVector(PenetrationVector) * 10.f, 10.f, FColor::Magenta, false, -1.f, 0, 2.f);
		UE_LOG(LogTemp, Warning, TEXT("[%s] MTD overlap with %s: %.2f cm"), *GetName(), *GetNameSafe(PenetratingAgainst.Get()), DeepestDepth);
	}
#endif
}

#if !UE_BUILD_SHIPPING
void UHexenCollisionComponent::DrawDebugVolume(const FVector& Location, const FQuat& Rotation, const FColor& Color) const
{
	// One shape at the volume's current position, and nothing else. Drawing the swept start AND end plus
	// a line between them every frame buried the one thing worth looking at in three times the clutter.
	const UWorld* World = GetWorld();
	if (!World || !CollisionObject)
	{
		return;
	}

	const FCollisionShape Shape = MakeSweepShape();
	if (Shape.IsCapsule())
	{
		DrawDebugCapsule(World, Location, Shape.GetCapsuleHalfHeight(), Shape.GetCapsuleRadius(), Rotation, Color, false, -1.f, 0, 1.f);
	}
	else if (Shape.IsBox())
	{
		DrawDebugBox(World, Location, Shape.GetExtent(), Rotation, Color, false, -1.f, 0, 1.f);
	}
	else
	{
		DrawDebugSphere(World, Location, Shape.GetSphereRadius(), 12, Color, false, -1.f, 0, 1.f);
	}
}
#endif

#if WITH_EDITOR
void UHexenCollisionComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	FName PropertyName = PropertyChangedEvent.Property ?
		PropertyChangedEvent.Property->GetFName() : NAME_None;
	if (PropertyName == GET_MEMBER_NAME_CHECKED(UHexenCollisionComponent, CollisionShape))
	{
		EnsureCollisionObject();
	}
	else if (PropertyName == GET_MEMBER_NAME_CHECKED(UHexenCollisionComponent, SphereRadius) ||
		PropertyName == GET_MEMBER_NAME_CHECKED(UHexenCollisionComponent, CapsuleRadius) ||
		PropertyName == GET_MEMBER_NAME_CHECKED(UHexenCollisionComponent, CapsuleHalfHeight) ||
		PropertyName == GET_MEMBER_NAME_CHECKED(UHexenCollisionComponent, BoxExtent))
	{
		ApplyShapeSize();
	}
}
#endif

void UHexenCollisionComponent::OnRegister()
{
	Super::OnRegister();

	// Not on the class default object / archetypes - those have no world or owner to attach a real
	// component to, and every actual instance builds its own below anyway.
	if (GetOwner() && !HasAnyFlags(RF_ClassDefaultObject | RF_ArchetypeObject))
	{
		EnsureCollisionObject();
	}
}

void UHexenCollisionComponent::EnsureCollisionObject()
{
	UClass* WantedClass = nullptr;
	switch (CollisionShape)
	{
	case EFdlCollisionShape::Sphere:  WantedClass = USphereComponent::StaticClass();  break;
	case EFdlCollisionShape::Capsule: WantedClass = UCapsuleComponent::StaticClass(); break;
	case EFdlCollisionShape::Box:     WantedClass = UBoxComponent::StaticClass();     break;
	default: break;
	}

	// Shape changed (or was cleared) - throw away what's there before building the replacement.
	if (CollisionObject && CollisionObject->GetClass() != WantedClass)
	{
		CollisionObject->DestroyComponent();
		CollisionObject = nullptr;
	}

	if (!WantedClass)
	{
		return;
	}

	if (!CollisionObject)
	{
		CollisionObject = NewObject<UPrimitiveComponent>(GetOwner(), WantedClass, NAME_None, RF_Transient);
		CollisionObject->CreationMethod = EComponentCreationMethod::Instance;
		CollisionObject->SetupAttachment(this);
		CollisionObject->RegisterComponent();
	}

	ApplyShapeSize();

	CollisionObject->SetCollisionObjectType(ECC_GameTraceChannel1);
	CollisionObject->SetCollisionResponseToAllChannels(ECR_Ignore);
	// Overlap, and both sides of every pair have to agree on it or no event is raised at all. This is the
	// setting that changes when the parked sweep comes back: a sweep only reports a usable
	// ImpactNormal/ImpactPoint for a BLOCKING hit, so RunLegacySweptDetection() needs ECR_Block here and
	// gets nothing but degenerate impact data with Overlap. The two mechanisms cannot both be live off
	// one channel, which is a good enough reason on its own to run one at a time.
	//
	// Nothing is physically blocked either way - the volume is QueryOnly and lives on its own channel
	// that everything else ignores.
	CollisionObject->SetCollisionResponseToChannel(ECC_GameTraceChannel1, ECR_Overlap);
	CollisionObject->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
	CollisionObject->SetGenerateOverlapEvents(true);

#if !UE_BUILD_SHIPPING
	// Visible everywhere but a dedicated server, so the shape can actually be seen while tuning it.
	if (GetNetMode() != NM_DedicatedServer)
	{
		CollisionObject->SetHiddenInGame(false);
		CollisionObject->SetVisibility(true);
	}

	// Yellow from the moment the shape exists, so "not touching" and "not yet initialised" never look
	// the same - a shape still wearing UShapeComponent's default pink is one that never got this far.
	if (UShapeComponent* Shape = Cast<UShapeComponent>(CollisionObject))
	{
		Shape->ShapeColor = ClearShapeColor;
	}
#endif
}

void UHexenCollisionComponent::ApplyShapeSize()
{
	if (USphereComponent* Sphere = Cast<USphereComponent>(CollisionObject))
	{
		Sphere->SetSphereRadius(SphereRadius);
	}
	else if (UCapsuleComponent* Capsule = Cast<UCapsuleComponent>(CollisionObject))
	{
		Capsule->SetCapsuleSize(CapsuleRadius, CapsuleHalfHeight);
	}
	else if (UBoxComponent* Box = Cast<UBoxComponent>(CollisionObject))
	{
		Box->SetBoxExtent(BoxExtent);
	}
}

USkeletalMeshComponent* UHexenCollisionComponent::FindDrivingMesh() const
{
	// The LAST mesh in the ownership chain, not the first, and the difference is not academic.
	//
	// A blade sits on a weapon actor, and that actor has a skeletal mesh of its own - the one the weapon
	// is rendered with. Taking the first match therefore answered "the weapon's own mesh" and never
	// reached the fighter holding it, which is wrong for both things this is used for:
	//
	//  - Tick ordering. Waiting on the weapon's mesh guarantees nothing, because the weapon's mesh is a
	//    rigid attachment whose transform comes from the character's pose. The whole intent - do not
	//    trace against a pose that has not been evaluated yet - was silently never achieved.
	//  - Any frame of reference that has to be independent of the blade. Freezing a point in the weapon
	//    mesh's space freezes it TO the blade: the point and the blade are then two rigid offsets under
	//    one hierarchy and cannot move apart by construction, whatever else is done to them.
	//
	// Walking to the end handles both shapes without a special case. A body hitbox's owner is the
	// character, whose own owner is a controller with no mesh, so the last match is still the character's.
	// A weapon's chain is weapon -> character -> controller, so the last match is the wielder's.
	USkeletalMeshComponent* Found = nullptr;
	for (const AActor* Actor = GetOwner(); Actor; Actor = Actor->GetOwner())
	{
		if (USkeletalMeshComponent* Mesh = Actor->FindComponentByClass<USkeletalMeshComponent>())
		{
			Found = Mesh;
		}
	}
	return Found;
}

void UHexenCollisionComponent::RefreshDrivingMesh()
{
	DrivingMesh = FindDrivingMesh();
}
