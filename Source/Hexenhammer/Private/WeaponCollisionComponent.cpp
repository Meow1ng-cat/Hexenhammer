// Fill out your copyright notice in the Description page of Project Settings.


#include "WeaponCollisionComponent.h"
#include "DrawDebugHelpers.h"
#include "Net/UnrealNetwork.h"

UWeaponCollisionComponent::UWeaponCollisionComponent()
{
}

void UWeaponCollisionComponent::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);
	DOREPLIFETIME(UWeaponCollisionComponent, DeflectionOffset);
	DOREPLIFETIME(UWeaponCollisionComponent, BladeContactPoint);
	DOREPLIFETIME(UWeaponCollisionComponent, BindTargetPoint);
	DOREPLIFETIME(UWeaponCollisionComponent, bBindTargetValid);
}

void UWeaponCollisionComponent::BeginPlay()
{
	Super::BeginPlay();

	WeaponActor = Cast<AHexenWeapon>(GetOwner());

	// The blade traces for as long as it's equipped, not just during attack animations: a fighter
	// standing in a guard has to actually cover that line, so an incoming strike meets the blade
	// rather than passing through it. What keeps a resting blade from re-registering hits every
	// tick is MinImpactSpeed, not an animation window. Call StopTrace() when sheathing/disarming.
	//
	// Started on clients as well - they need the continuous penetration half for the constraint IK,
	// while the discrete damage sweep inside it stays gated on authority.
	StartTrace();
}

void UWeaponCollisionComponent::OnHexenOverlapBegin(UHexenCollisionComponent* OtherVolume, UPrimitiveComponent* OtherShape)
{
	UWeaponCollisionComponent* OtherWeapon = Cast<UWeaponCollisionComponent>(OtherVolume);
	if (!OtherWeapon || !CollisionObject)
	{
		return;
	}

	// The same blade touching again while the bind is still being held out. Nothing is re-frozen: the
	// contact never really ended, the tail just started early, so put it back on the timer and leave the
	// target exactly where it was. Re-freezing here would move the target forward to wherever the swing
	// had got to, which is the failure this whole design exists to avoid.
	if (bBindTargetValid && BoundPartner.Get() == OtherWeapon)
	{
		bPartnerOverlapping = true;
		BindHoldRemaining = BindHoldTime;
		return;
	}

	// One bind at a time, and the one already running keeps it. A second blade arriving mid-bind is a
	// real situation and this handles it badly on purpose - it is a case worth getting wrong plainly
	// rather than getting subtly wrong in a way that has to be untangled from everything else.
	if (bBindTargetValid)
	{
		return;
	}

	// Where the blades MET, not where they are now. By the time this fires the pose has already been
	// evaluated and the swing has carried the blade through, so the second question has no good answer.
	FVector ContactWorld;
	float RewindDistance = 0.f;
	if (!ComputeFirstTouchPoint(OtherWeapon, OtherShape, ContactWorld, RewindDistance))
	{
		return;
	}

	// The touched spot, recorded on the blade itself, so the tick can follow where the swing carries it.
	BindLocalContact = CollisionObject->GetComponentTransform().InverseTransformPosition(ContactWorld);
	BladeContactPoint = ContactWorld;

	// The same spot, recorded in the FIGHTER's frame, where the swing cannot reach it. From here the two
	// diverge, and that divergence is the whole block - it is what the solver is handed as the difference
	// between where weaponBone is put and where it is asked to go, and with no difference FABRIK has
	// nothing to do and the mechanism is dead on its feet.
	//
	// Resolved again here rather than trusted from BeginPlay: a weapon gets its owner after it is
	// spawned, so at BeginPlay the chain often stops at the weapon itself.
	RefreshDrivingMesh();
	const USkeletalMeshComponent* Mesh = GetDrivingMesh();

#if !UE_BUILD_SHIPPING
	// The frame must not be rigid with the blade. If it belongs to this same weapon, then the frozen
	// target and the contact point are two fixed offsets under one hierarchy: they travel together
	// exactly, the gap is zero on every frame of every bind, and nothing downstream can ever move an arm.
	// It is a silent failure with no symptom of its own, so it gets a loud one.
	if (Mesh && Mesh->GetOwner() == GetOwner())
	{
		UE_LOG(LogTemp, Error, TEXT("%s: bind frame resolved to this weapon's own mesh (%s) - the target is rigid with the blade and the solver will be handed a zero correction. The weapon has no owning fighter, or its ownership was not set before the clash."),
			*GetNameSafe(GetOwner()), *Mesh->GetName());
	}
#endif

	// No mesh at all leaves BindTargetMeshLocal holding a world position, which the tick then republishes
	// unchanged - a freeze in world space. Wrong if the fighter walks, but it still holds the blade,
	// which is more than a frame rigid with the blade can say.
	BindTargetMeshLocal = Mesh
		? Mesh->GetComponentTransform().InverseTransformPosition(ContactWorld)
		: ContactWorld;
	BindTargetPoint = ContactWorld;

	BoundPartner = OtherWeapon;
	bBindTargetValid = true;
	bPartnerOverlapping = true;
	BindHoldRemaining = BindHoldTime;
	BindTicks = 0;
	BindMaxGap = 0.f;

	// Both blades raise their own BeginOverlap against each other, so each announces its own clash and
	// neither has to reach across and broadcast on the other's behalf - which is what the old one-shot
	// hit path had to do, and what made a clash fire twice whenever both sweeps happened to see it.
	const FVector ClosingVelocity = GetLastComputedVelocity() - OtherWeapon->GetLastComputedVelocity();
	const float ClosingSpeed = ClosingVelocity.Size() / 100.f; // cm/s -> m/s
	OnWeaponDeflected.Broadcast(OtherWeapon->GetOwner(), ClosingVelocity.GetSafeNormal(), ClosingSpeed);
	OnWeaponBlocked.Broadcast(OtherWeapon->GetOwner());

#if !UE_BUILD_SHIPPING
	if (bDrawDebugTrace)
	{
		// rewind is how far back the contact had to be walked to reach the moment the blades actually
		// touched - in other words how much of the crossing one tick swallowed before anything could be
		// told about it. A few centimetres is a slow contact caught early; tens of centimetres means the
		// blade went most of the way through between two samples, and no correction applied after the
		// fact can undo that. It is the number that says whether the parked sweep is wanted back.
		UE_LOG(LogTemp, Warning, TEXT("[BIND] %s ENGAGED with %s at %s (%.1f m/s closing, rewound %.1fcm)"),
			*GetNameSafe(GetOwner()), *GetNameSafe(OtherWeapon->GetOwner()),
			*ContactWorld.ToCompactString(), ClosingSpeed, RewindDistance);
	}
#endif
}

void UWeaponCollisionComponent::OnHexenOverlapEnd(UHexenCollisionComponent* OtherVolume, UPrimitiveComponent* OtherShape)
{
	// Only the blade that actually holds the bind can end it. Without this, a second weapon brushing past
	// and leaving would release a bind it was never part of.
	if (!bBindTargetValid || BoundPartner.Get() != OtherVolume)
	{
		return;
	}

	// Stops the timer being refreshed; the tick runs it down and lets go. Not released outright, because
	// the animation for these bones cannot even have been switched off yet on the frame the blades met -
	// see BindHoldTime. Ending here would mean the mechanism was never once applied to a fast strike.
	bPartnerOverlapping = false;
}

void UWeaponCollisionComponent::ReleaseBind()
{
#if !UE_BUILD_SHIPPING
	// The one line worth reading after a clash. ticks says whether the contact lasted long enough for
	// anything to happen at all - at 15 m/s two blades cross in one or two of them, and a bind that short
	// exonerates the rig entirely, because it was never given a frame in which the target and the blade
	// were in different places. maxGap says how far the solver ever fell behind: zero across a long bind
	// means it held, and a large number means it was asked and could not.
	UE_LOG(LogTemp, Warning, TEXT("[BIND] %s RELEASED from %s after %d tick(s), widest gap %.1fcm"),
		*GetNameSafe(GetOwner()), *GetNameSafe(BoundPartner.IsValid() ? BoundPartner->GetOwner() : nullptr),
		BindTicks, BindMaxGap);
#endif

	bBindTargetValid = false;
	bPartnerOverlapping = false;
	BindHoldRemaining = 0.f;
	BoundPartner = nullptr;
	BindTicks = 0;
	BindMaxGap = 0.f;
}

void UWeaponCollisionComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

	// Decided on the server. Clients read BladeContactPoint, BindTargetPoint and bBindTargetValid and
	// pose off those, so every machine holds the blade in the same place rather than each measuring its
	// own slightly different answer.
	if (!GetOwner()->HasAuthority() || !bBindTargetValid || !CollisionObject)
	{
		return;
	}

	// A partner destroyed or unequipped mid-bind. EndOverlap does fire for a destroyed actor, but not for
	// a component whose owner is torn down out from under it, and a bind with nothing on the other side
	// of it would hold the arm forever.
	if (!BoundPartner.IsValid())
	{
		ReleaseBind();
		return;
	}

	// Refreshed while they are still touching, run down once they are not. A bind of any real duration
	// therefore ends when the blades part and this decides nothing; what it decides is the tail on the
	// one-frame contacts, which is the only kind a fast strike produces.
	if (bPartnerOverlapping)
	{
		BindHoldRemaining = BindHoldTime;
	}
	else
	{
		BindHoldRemaining -= DeltaTime;
		if (BindHoldRemaining <= 0.f)
		{
			ReleaseBind();
			return;
		}
	}

	// Two points, and the distance between them is the whole of the mechanism.
	//
	// The first rides with the swing: the material spot on this blade that was touched, carried wherever
	// the animation underneath takes it. The second does not: where that spot was when the blades met,
	// held in the fighter's frame so it travels with them but is untouched by the arm swinging on. The
	// rig closes the gap, and closing it is the blade being stopped.
	BladeContactPoint = CollisionObject->GetComponentTransform().TransformPosition(BindLocalContact);

	if (const USkeletalMeshComponent* Mesh = GetDrivingMesh())
	{
		BindTargetPoint = Mesh->GetComponentTransform().TransformPosition(BindTargetMeshLocal);
	}

	// Not "how far the blade has overrun" - the blade is read after the rig has posed it, so this is what
	// the solver still owes after doing whatever it did. It falls to zero when the solve lands.
	const float Gap = (FVector(BindTargetPoint) - FVector(BladeContactPoint)).Size();
	++BindTicks;
	BindMaxGap = FMath::Max(BindMaxGap, Gap);

#if !UE_BUILD_SHIPPING
	if (bLogTrajectory)
	{
		UE_LOG(LogTemp, Warning, TEXT("[BIND] %s tick=%d gap=%.1fcm partner=%s"),
			*GetNameSafe(GetOwner()), BindTicks, Gap, *GetNameSafe(BoundPartner->GetOwner()));
	}
#endif
}

void UWeaponCollisionComponent::TickBindServo_Parked(float DeltaTime)
{
	if (!GetOwner()->HasAuthority())
	{
		return;
	}

	// A bind outlives the frames the sweep can see it on. At speed the animation carries the blade past
	// the other one between two samples, so contact reads as lost while the blades are still very much
	// engaged - and the correction would be thrown away one frame before the rig got to apply it.
	UWeaponCollisionComponent* FreshContact = Cast<UWeaponCollisionComponent>(PenetratingAgainst.Get());
	if (FreshContact)
	{
		BoundPartner = FreshContact;
		BindHoldRemaining = BindHoldTime;
	}
	else if (BindHoldRemaining > 0.f)
	{
		BindHoldRemaining -= DeltaTime;
	}
	else
	{
		BoundPartner = nullptr;
	}

	if (FreshContact)
	{
		// Kept current while the bind lasts, not frozen at the moment of the registered hit: the blades
		// slide along one another, and the rig places weapon_contact here to get its leverage.
		if (!LastContactPoint.IsNearlyZero())
		{
			BladeContactPoint = LastContactPoint;
		}

		// What each side brings to the bind. Two terms, and the first is the one a purely kinetic
		// comparison was missing: a blade standing still in a guard has no kinetic energy at all, so it
		// used to offer no resistance whatever and every strike sailed through a stance untouched.
		//
		// The hold term fixes that because it does not depend on motion. Every blade is pulled toward the
		// pose its animation wants, mid-swing or at rest alike, and that pull is what has to be overcome
		// to move it. The kinetic term then adds whatever the blade is actually carrying on top, so a fast
		// strike still beats a slow one from the same fighter.
		const FVector MyVelocity = GetLastComputedVelocity();
		const FVector OtherVelocity = FreshContact->GetLastComputedVelocity();

		const float MyHold = FMath::Square(HoldSpeed * 100.f);            // m/s -> cm/s, to match velocity
		const float OtherHold = FMath::Square(FreshContact->HoldSpeed * 100.f);
		const float MyPush = 0.5f * Mass * (MyVelocity.SizeSquared() + MyHold);
		const float OtherPush = 0.5f * FreshContact->Mass * (OtherVelocity.SizeSquared() + OtherHold);
		const float TotalPush = MyPush + OtherPush;

		// Still no branch on "blocked" or "got through". Two fighters standing gives a half and the blades
		// hold each other; a strike far outweighing the other side's hold drives this toward zero and
		// ploughs on through, which is mal pare and costs no special handling; a parry swung into the
		// strike adds its kinetic term to the hold and resists harder than standing would - so an active
		// defence beats a passive one, which is as it should be.
		const float ResistFraction = TotalPush > KINDA_SMALL_NUMBER ? OtherPush / TotalPush : 0.f;

		// How far into the other blade this one currently is. Where it comes from - a swept first touch
		// or an overlap query - decides what shape it has, so only its component along the normal is
		// used below; see the plane placement.
		const FVector Overrun(PenetrationVector);

		// Establish or refresh the plane this blade is not allowed to cross.
		//
		// Only the part of the overrun that lies along the normal goes into placing it. The rest is
		// motion across the other blade rather than into it, and constraining that is exactly what would
		// glue two crossed blades together instead of letting them ride on one another. Everything a
		// bind actually does - winding, sliding, taking the weak - lives in that tangential part, and
		// the plane leaves it untouched by construction rather than by a rule written for it.
		FVector Normal = LastContactNormal.GetSafeNormal();
		if (Normal.IsNearlyZero())
		{
			Normal = Overrun.GetSafeNormal();
		}

		if (!Normal.IsNearlyZero() && CollisionObject && FreshContact->CollisionObject)
		{
			const bool bRelatch = !bBindLatched || LatchedAgainst.Get() != FreshContact;
			if (bRelatch)
			{
				BindPlaneNormal = Normal;
			}
			else
			{
				// Turned, not snapped. Two crossed blades sliding on one another hand back a normal that
				// can jump from one edge to the next between frames, and the plane would take the arm
				// with it. See BindNormalTurnRate.
				BindPlaneNormal = FMath::VInterpNormalRotationTo(BindPlaneNormal, Normal, DeltaTime, BindNormalTurnRate);
			}

			if (bRelatch)
			{
				// Measured once, at the moment the blades meet: how far apart along the normal they were
				// standing when they touched, plus however deep this first sample already found them.
				// From here the plane holds that distance and only yielding moves it.
				//
				// Re-deriving this every frame instead - which is what an earlier pass did - lets the
				// plane follow the blade in as it ploughs, so it constrains nothing at all. The whole
				// value of latching is that the plane stops being a function of where the blade got to.
				const float Separation = FVector::DotProduct(
					CollisionObject->GetComponentLocation() - FreshContact->CollisionObject->GetComponentLocation(),
					BindPlaneNormal);
				const float DepthAlongNormal = FMath::Max(0.f, FVector::DotProduct(Overrun, BindPlaneNormal));

				BindSeparation = Separation + DepthAlongNormal;
				bBindLatched = true;
				LatchedAgainst = FreshContact;
			}
		}

		// Kept for the frames the sweep goes quiet on, so a held bind can go on yielding at the rate the
		// last real measurement earned rather than freezing solid.
		BindResistFraction = ResistFraction;
		// Where the contact sits on THIS blade, in its own frame, refreshed every time the sweep sees it
		// rather than latched once. The point where two blades touch travels along both of them as they
		// wind and slide, and that travelling is the bind. Holding it at one spot on the other weapon
		// welds the two together there instead - the same sticking that had to come off the weapon
		// transform earlier, only moved into the rig.
		BindLocalContact = CollisionObject->GetComponentTransform()
			.InverseTransformPosition(FVector(BladeContactPoint));
		// The normal points out of the other blade and towards this one, so the other blade closing on
		// this one is motion along it, not against it.
		BindApproachSpeed = FMath::Max(0.f, FVector::DotProduct(OtherVelocity - MyVelocity, BindPlaneNormal));

		PreviousOverrun = Overrun.Size();
	}
	else
	{
		// No fresh contact - nothing to compare next frame against.
		PreviousOverrun = 0.f;
	}

	// Measured against the other blade, so both fighters are free to move without dragging their
	// weapons through one another.
	const UPrimitiveComponent* PartnerBlade = BoundPartner.IsValid() ? BoundPartner->CollisionObject : nullptr;

	if (bBindLatched && PartnerBlade && CollisionObject)
	{
		// The plane gives way, at the share of the closing speed the other blade has earned. This is the
		// same energy balance as above rather than a second rule bolted on: applied as a speed instead
		// of as a jump, it is what turns "teleport 45cm" into a strong blow driving a weak parry back
		// over several frames - visibly, with the arm being pushed - while an even contest barely moves
		// it and a beaten attack is stopped dead. Mal pare still costs no branch.
		const float YieldSpeed = BindResistFraction * BindApproachSpeed * BindYieldScale;
		BindSeparation -= YieldSpeed * DeltaTime;

		const float DistancePastPlane = FVector::DotProduct(
			CollisionObject->GetComponentLocation() - PartnerBlade->GetComponentLocation(),
			BindPlaneNormal) - BindSeparation;

		// A servo on the constraint, not a request rebuilt from nothing each frame. What it reads is
		// where the blade actually ended up, which already contains however much of last frame's offset
		// the rig chose to deliver - so it needs no view inside the rig to stay honest. Short of the
		// plane it asks for more; past it, it gives some back.
		FVector Offset(DeflectionOffset);
		if (DistancePastPlane < 0.f)
		{
			Offset += BindPlaneNormal * (-DistancePastPlane * DeflectionScale);
		}
		else
		{
			// Clear of the plane, so part of what is being applied has stopped being needed - most often
			// because the plane has just yielded out from under it. Give back that surplus only, and
			// never more than is actually being applied along the normal.
			const float AppliedAlongNormal = FVector::DotProduct(Offset, BindPlaneNormal);
			Offset -= BindPlaneNormal * FMath::Min(DistancePastPlane, FMath::Max(0.f, AppliedAlongNormal));
		}

		DeflectionOffset = Offset.GetClampedToMaxSize(MaxDeflectionOffset);

		// Where this blade's contact point has to be for the two weapons to stop overlapping, taken
		// straight off the geometry the sweep measured this frame - not off the latched plane.
		//
		// The plane cannot be the reference for this, and measuring against it was the mistake. It is
		// pinned once and the fight moves on, so it drifts: the logs had DistancePastPlane reporting a
		// tidy -3cm while the sweep, looking at the actual shapes, reported 29cm of overlap. A target
		// built on the first number asks the arm for almost nothing while the blades sit a quarter of a
		// metre inside one another.
		//
		// The penetration vector has no such failure mode. It is re-measured every frame from the shapes
		// themselves, it is by construction the shortest way out - so it removes the overlap and nothing
		// else, leaving sliding along the blades untouched - and it needs nothing latched at all.
		//
		// Scaled by this blade's share, so the two weapons between them give up exactly the overlap and
		// mal pare falls out of the split: a fighter who has to absorb the whole contact is moved the
		// whole way, and one who is overwhelming the other is barely moved and ploughs on through.
		const FVector MyContact = CollisionObject->GetComponentTransform()
			.TransformPosition(BindLocalContact);
		const FVector Separating = FVector(PenetrationVector) * BindResistFraction;

		// Only where there is a measurement this frame. On the frames the sweep goes quiet there is no
		// honest answer to give the rig, and inventing one from a stale reading is how the target ends up
		// somewhere the blades are not; the offset below decays instead and the pose eases back.
		bBindTargetValid = !Separating.IsNearlyZero();
		if (bBindTargetValid)
		{
			BindTargetPoint = MyContact + Separating;
		}

		// Carried with this blade on the frames the sweep goes quiet, rather than left standing where it
		// was last measured - a point frozen in the world while the blade flies on has the rig levering
		// about somewhere off the weapon entirely.
		if (!FreshContact)
		{
			BladeContactPoint = MyContact;
		}

#if !UE_BUILD_SHIPPING
		if (bLogTrajectory)
		{
			// behind is the one number that says whether the constraint is holding: negative means the
			// blade is inside the other one and the plane is being crossed, near zero means it is riding
			// the plane as it should. yield is how fast the plane is being driven back, which is mal pare
			// happening or not happening.
			const float ContactOffBlade = (FVector(BladeContactPoint) - CollisionObject->GetComponentLocation()).Size();
			// pin is how far the arm is being asked to drag the blade to reach where it is being held.
			// Where behind says whether the constraint is satisfied, pin says what it is costing - and
			// once pin exceeds what an arm can deliver, behind is on its way to breaking the bind.
			UE_LOG(LogTemp, Warning, TEXT("[BIND] %s behind=%.1fcm yield=%.1fcm/s frac=%.2f -> offset=%.1fcm (asked=%.1f) | overrun=%.1f | contactOffBlade=%.0fcm"),
				*GetNameSafe(GetOwner()), DistancePastPlane, YieldSpeed, BindResistFraction,
				FVector(DeflectionOffset).Size(), PreviousAsked, PreviousOverrun, ContactOffBlade);
		}
#endif
		PreviousAsked = FVector(DeflectionOffset).Size();

		// Broken by the blades coming apart - a fighter having overcome the bind - rather than by the
		// sampling losing sight of them, which is what BindHoldTime is for.
		if (DistancePastPlane > BindReleaseDistance)
		{
			bBindLatched = false;
		}
		// Or broken the other way, which is the case that was missing: driven so far past the plane that
		// the arm plainly never got anywhere near the pin. That is a parry that has been beaten, and it
		// should read as one - the blade carries on and the hit lands - instead of the bind grinding on
		// for a second at a time with the correction stuck against its ceiling and nothing resolving.
		else if (DistancePastPlane < -BindBreakDistance)
		{
			bBindLatched = false;
			BoundPartner = nullptr;
			BindHoldRemaining = 0.f;
		}
	}
	else
	{
		bBindLatched = false;
		bBindTargetValid = false;
		PreviousAsked = 0.f;

		if (!FVector(DeflectionOffset).IsNearlyZero())
		{
			// Bind released - let the arm ease back onto the animated path.
			DeflectionOffset = FMath::VInterpTo(DeflectionOffset, FVector::ZeroVector, DeltaTime, DeflectionRecoverySpeed);
		}
	}

	// Nothing writes the weapon's transform from here. The rig is the only thing that moves the blade,
	// which is what keeps it attached to the hand: an offset applied to the weapon actor as well would
	// be the same correction counted twice, and the second copy has no arm behind it.
}

/**
 * PARKED with the mechanism that called it. Its only caller is
 * UHexenCollisionComponent::RunLegacySweptDetection(), so with that not running, nothing below fires -
 * including ResolveBodyHit(), which means blade-vs-body damage is currently not being dealt at all.
 *
 * That is a deliberate omission and not an oversight. Damage needs a surface normal to tell a cut from a
 * blow, and the only honest source of one was the sweep's ImpactNormal; an overlap event carries no
 * usable normal, and inventing one from the swing direction would make every hit read as square-on,
 * which is worse than no damage because it looks like it works. Damage comes back with
 * UpdatePenetration(), whose MTD direction is a real normal.
 */
void UWeaponCollisionComponent::OnHexenHit(const FHitResult& Hit, const FVector& RelativeVelocity)
{
	if (!GetOwner()->HasAuthority())
	{
		return;
	}

	UPrimitiveComponent* OtherComp = Hit.GetComponent();
	if (!OtherComp)
	{
		return;
	}

	UHexenCollisionComponent* OtherHexenComp = Cast<UHexenCollisionComponent>(OtherComp->GetAttachParent());
	if (!OtherHexenComp)
	{
		return;
	}

	if (UWeaponCollisionComponent* OtherWeapon = Cast<UWeaponCollisionComponent>(OtherHexenComp))
	{
		ResolveWeaponClash(OtherWeapon, Hit, RelativeVelocity);
	}
	else if (UBodyCollisionComponent* OtherBody = Cast<UBodyCollisionComponent>(OtherHexenComp))
	{
		ResolveBodyHit(OtherBody, Hit, RelativeVelocity);
	}
}

void UWeaponCollisionComponent::ResolveWeaponClash(UWeaponCollisionComponent* OtherWeapon, const FHitResult& Hit, const FVector& RelativeVelocity)
{
	// Both blades are tracing, so both of their sweeps can find this same clash on the same tick.
	// If the other weapon already registered us as hit, it already resolved (and applied to both
	// sides), so don't do it twice.
	if (OtherWeapon->IsActorOnHitCooldown(GetOwner()))
	{
		return;
	}

	// The deflection itself is no longer decided here. This fires once per clash, while the bind is a
	// running thing - so the momentum coupling lives in TickComponent and this is left with what really
	// is a one-off: recording where the blades met, and telling anyone listening that they did.
	//
	// Both blades record the same world point. It's a different distance from each hand, which is what
	// gives each of them its own leverage on its own arm.
	BladeContactPoint = Hit.ImpactPoint;
	OtherWeapon->BladeContactPoint = Hit.ImpactPoint;

	const FVector HitImpactNormal(Hit.ImpactNormal);
	const FVector ImpactNormal = HitImpactNormal.IsNearlyZero() ? -RelativeVelocity.GetSafeNormal() : HitImpactNormal;
	const FVector ClosingVelocity = RelativeVelocity - OtherWeapon->GetLastComputedVelocity();
	const float ClosingSpeed = ClosingVelocity.Size() / 100.f; // cm/s -> m/s

	OnWeaponDeflected.Broadcast(OtherWeapon->GetOwner(), ClosingVelocity.GetSafeNormal(), ClosingSpeed);
	OtherWeapon->OnWeaponDeflected.Broadcast(GetOwner(), -ClosingVelocity.GetSafeNormal(), ClosingSpeed);

	OnWeaponBlocked.Broadcast(OtherWeapon->GetOwner());
	OtherWeapon->OnWeaponBlocked.Broadcast(GetOwner());

#if !UE_BUILD_SHIPPING

	if (!bDrawDebugTrace) { return; }
	const float ArrowLength = 80.f;
	DrawDebugDirectionalArrow(GetWorld(), Hit.ImpactPoint, Hit.ImpactPoint + ClosingVelocity.GetSafeNormal() * ArrowLength, 10.f, FColor::Green, false, 2.f, 0, 2.f);
	DrawDebugDirectionalArrow(GetWorld(), Hit.ImpactPoint, Hit.ImpactPoint + ImpactNormal * ArrowLength, 10.f, FColor::Red, false, 2.f, 0, 2.f);
#endif
}

void UWeaponCollisionComponent::ResolveBodyHit(UBodyCollisionComponent* OtherBody, const FHitResult& Hit, const FVector& RelativeVelocity)
{
	const FVector VelocityNormalized = RelativeVelocity.GetSafeNormal();
	const float Speed = RelativeVelocity.Size() / 100.f; // cm/s -> m/s

	const FVector ImpactNormal = Hit.ImpactNormal;
	const float GlancingHitFactor = FVector::DotProduct(VelocityNormalized, ImpactNormal);

	// Was the target struck by the sharpened edge or the flat of the blade?
	const FVector Forward = CollisionObject->GetForwardVector();
	const FVector Up = CollisionObject->GetUpVector();
	const FVector BladePlaneNormal = FVector::CrossProduct(Forward, Up).GetSafeNormal();
	float FlatsideHitFactor = FVector::DotProduct(VelocityNormalized, BladePlaneNormal);
	FlatsideHitFactor = IsDoubleEdged ? FMath::Abs(FlatsideHitFactor) : FMath::Max(0.f, FlatsideHitFactor);

	const float HitEnergy = 0.5f * Mass * Speed * Speed * FMath::Max(0.f, GlancingHitFactor);
	const float HitPiercing = Sharpness * HitEnergy * FlatsideHitFactor;

	if (HitPiercing >= OtherBody->Resilience)
	{
		OtherBody->HandleDamage(EDamageType::Cutting);
	}
	else
	{
		OtherBody->HandleDamage(EDamageType::Mauling);
	}

#if !UE_BUILD_SHIPPING
	if (bDrawDebugTrace)
	{
		UE_LOG(LogTemp, Warning, TEXT("[%s] body hit on %s: energy %.0f, piercing %.0f vs resilience %.0f -> %s"),
			*GetName(), *GetNameSafe(OtherBody->GetOwner()), HitEnergy, HitPiercing, OtherBody->Resilience,
			HitPiercing >= OtherBody->Resilience ? TEXT("cutting") : TEXT("mauling"));
	}
#endif
}
