// Fill out your copyright notice in the Description page of Project Settings.


#include "HexenCombatAnimInstance.h"
#include "HexenhammerCharacter.h"
#include "HexenWeapon.h"
#include "WeaponCollisionComponent.h"
#include "Engine/Engine.h"
#include "DrawDebugHelpers.h"

void UHexenCombatAnimInstance::NativeInitializeAnimation()
{
	Super::NativeInitializeAnimation();
	OwnerCharacter = Cast<AHexenhammerCharacter>(TryGetPawnOwner());
}

void UHexenCombatAnimInstance::ApplyTestOverride()
{
	// Bypasses the entire detection chain and hands the rig fixed values, so "is the rig wired up
	// correctly" can be answered without a clash ever happening. If the arm moves with this on,
	// everything from the AnimGraph down is fine and the fault is upstream; if it doesn't, nothing
	// upstream could ever have shown up anyway.
	// Every route the rig might read, filled at once: the rotation delta, the clamped correction
	// vector, and the contact point/target pair. Which one the rig is actually wired to is exactly
	// what is in question, so the test must not assume an answer.
	WeaponHandDeltaRotation = TestRotation.Quaternion();
	WeaponBlockCorrection = TestCorrection;
	WeaponBlockOverflow = FVector::ZeroVector;
	WeaponContactTarget = WeaponContactPoint + TestCorrection;
	WeaponBlockAlpha = 1.f;
	bIsBladeBlocked = true;
}

void UHexenCombatAnimInstance::NativeUpdateAnimation(float DeltaSeconds)
{
	Super::NativeUpdateAnimation(DeltaSeconds);

	if (!OwnerCharacter.IsValid())
	{
		// The pawn may not have been possessed yet the first few frames after this AnimInstance is created.
		OwnerCharacter = Cast<AHexenhammerCharacter>(TryGetPawnOwner());
	}

	AHexenWeapon* Weapon = OwnerCharacter.IsValid() ? OwnerCharacter->ActiveWeapon : nullptr;
	UWeaponCollisionComponent* WeaponCollision = Weapon ? Weapon->GetWeaponCollision() : nullptr;

	if (!WeaponCollision)
	{
		WeaponHandIKOffset = FVector::ZeroVector;
		WeaponBlockCorrection = FVector::ZeroVector;
		WeaponBlockOverflow = FVector::ZeroVector;
		WeaponHandDeltaRotation = FQuat::Identity;
		bIsBladeBlocked = false;
		// Still eased rather than zeroed outright, so losing the weapon mid-block releases the arm
		// smoothly instead of snapping it back.
		WeaponBlockAlpha = FMath::FInterpTo(WeaponBlockAlpha, 0.f, DeltaSeconds, BlockAlphaInterpSpeed);

		if (bForceTestRotation)
		{
			ApplyTestOverride();
		}

#if !UE_BUILD_SHIPPING
		if (bDrawDebugIK && GEngine)
		{
			// Naming which link is missing rather than just reporting zeroes - "no weapon" and "weapon
			// but no penetration" are very different problems.
			GEngine->AddOnScreenDebugMessage(reinterpret_cast<uint64>(this), 0.f, FColor::Red,
				FString::Printf(TEXT("[IK] no weapon collision (pawn: %s, weapon: %s)"),
					OwnerCharacter.IsValid() ? TEXT("ok") : TEXT("NULL"),
					Weapon ? TEXT("ok") : TEXT("NULL")));
		}
#endif
		return;
	}

	const USkeletalMeshComponent* OwningMesh = GetOwningComponent();
	const FTransform ComponentToWorld = OwningMesh ? OwningMesh->GetComponentTransform() : FTransform::Identity;

	// --- Is the blade blocked, and by how much -------------------------------------------------
	// Computed first because everything below keys off it. It used to sit at the bottom, which meant
	// the rotation above it ran on the previous frame's answer - and with a clash lasting two or three
	// frames, being one frame late is most of the effect gone.
	//
	// PenetrationVector arrives in world space (both the MTD query and the sweep work there) while
	// everything downstream is component space. It's a direction-and-length, not a position, so only
	// the rotation part of the transform applies: InverseTransformVector, not ...Position.
	// Zero for as long as UpdatePenetration() stays parked - nothing measures overlap depth any more, so
	// nothing fills PenetrationVector. Kept live rather than deleted because the moment that query comes
	// back this is the path the depth arrives on, and it costs one transform of a zero vector.
	const FVector FullCorrection = ComponentToWorld.InverseTransformVector(WeaponCollision->PenetrationVector);
	const float FullSize = FullCorrection.Size();

	// One source, and only one. This used to also key off the measured overrun and off DeflectionOffset,
	// which meant three things could each hold the arm and any of them could be the one that would not
	// let go. The weapon's overlap state is now the whole answer: it goes true on BeginOverlap and false
	// on EndOverlap, so the alpha lasts exactly as long as the blades are touching, and when it lasts
	// longer there is one place to look.
	bIsBladeBlocked = WeaponCollision->bBindTargetValid;

	// --- Where the blades met, and where that point should go ----------------------------------
	// A position this time, so the actor's origin does belong in the conversion.
	WeaponContactPoint = ComponentToWorld.InverseTransformPosition(WeaponCollision->BladeContactPoint);
	// While a bind holds, the rig solves to where the blade is being HELD - not to where its own
	// animation has carried it, plus a correction. That distinction is the whole point. A target anchored
	// to WeaponContactPoint advances with the swing, so the rig faithfully follows the animation half a
	// metre forward and adds its correction on top; authority over the arm gets taken away from the
	// animation and handed to something that is still a function of the animation, and the blade is never
	// held, only trailed behind its own swing.
	//
	// Deliberately unclamped on that path. What the arm cannot reach has to show up as the arm visibly
	// failing to reach, because that is the thing to look at - a correction quietly clamped back towards
	// the animated pose looks identical to no correction at all.
	//
	// Outside a bind the fallback is what it always was, and now resolves to WeaponContactPoint exactly:
	// DeflectionOffset is only ever written by the parked servo, so it stays zero.
	WeaponContactTarget = WeaponCollision->bBindTargetValid
		? ComponentToWorld.InverseTransformPosition(WeaponCollision->BindTargetPoint)
		: WeaponContactPoint
			+ ComponentToWorld.InverseTransformVector(WeaponCollision->DeflectionOffset)
				.GetClampedToMaxSize(MaxIKCorrection);

	// --- Turn the weapon about the grip ---------------------------------------------------------
	// Two vectors from the pivot - one to where the contact is, one to where it should be - and the quat
	// between them. Using last frame's hand position as the pivot is fine: it only sets how large the
	// swing comes out, and a frame of staleness changes that by nothing that matters. What must not come
	// from there is the pose this gets applied to; the rig supplies that, unpolluted by our own output.
	const FVector Pivot = OwningMesh
		? OwningMesh->GetSocketTransform(WeaponHandBoneName, RTS_Component).GetLocation()
		: FVector::ZeroVector;
	const FVector PivotToContact = WeaponContactPoint - Pivot;
	const FVector PivotToTarget = WeaponContactTarget - Pivot;

	WeaponHandDeltaRotation = (bIsBladeBlocked && !PivotToContact.IsNearlyZero() && !PivotToTarget.IsNearlyZero())
		? FQuat::FindBetweenVectors(PivotToContact, PivotToTarget)
		: FQuat::Identity;

	// --- Split the correction between what the arm can take and what it can't -------------------
	// Asking a skeleton to swallow the whole thing is what tears the pose apart once the animation has
	// carried the blade well past the contact. The remainder isn't the skeleton's problem to solve; it
	// belongs to whatever clamps the swing and the character's movement.
	WeaponHandIKOffset = ComponentToWorld.InverseTransformVector(WeaponCollision->DeflectionOffset);
	if (FullSize > MaxIKCorrection)
	{
		const FVector Direction = FullCorrection / FullSize;
		WeaponBlockCorrection = Direction * MaxIKCorrection;
		WeaponBlockOverflow = Direction * (FullSize - MaxIKCorrection);
	}
	else
	{
		WeaponBlockCorrection = FullCorrection;
		WeaponBlockOverflow = FVector::ZeroVector;
	}

	// Snapped on, eased off. A block has to be at full strength on the very frame contact happens -
	// easing in spreads it over exactly the handful of frames the blade is in contact during a fast
	// swing, which is how the correction ends up too weak to matter. Releasing gradually is fine and
	// still avoids the pose popping when the blades separate.
	WeaponBlockAlpha = bIsBladeBlocked
		? 1.f
		: FMath::FInterpTo(WeaponBlockAlpha, 0.f, DeltaSeconds, BlockAlphaInterpSpeed);

	if (bForceTestRotation)
	{
		ApplyTestOverride();
	}

#if !UE_BUILD_SHIPPING
	// Drawn from here rather than from the weapon, because these are the two points the rig is actually
	// handed - taken after the component-space conversion and turned back into world only to be drawn.
	// A discrepancy between the weapon's world values and these would be a bug in that conversion, and
	// drawing the weapon's copy instead would hide exactly that.
	//
	// What they are, in the rig's terms: yellow is the position weaponBone is placed at, red is the
	// effector the solver drags it to, pulling the chain above it along. Note that this view cannot by
	// itself prove the solve failed - see the warning on WeaponContactPoint, which is measured from the
	// blade AFTER the rig has had its say, so a solver doing its job puts the yellow ball inside the red
	// one and leaves it there.
	if (bIsBladeBlocked && OwningMesh)
	{
		const FVector ContactWorld = ComponentToWorld.TransformPosition(WeaponContactPoint);
		const FVector TargetWorld = ComponentToWorld.TransformPosition(WeaponContactTarget);
		const FVector TargetDrawn = TargetWorld + DebugContactSeparation;

		DrawDebugSphere(GetWorld(), ContactWorld, DebugContactRadius, 12, FColor::Yellow, false, -1.f, 0, 1.f);
		DrawDebugSphere(GetWorld(), TargetDrawn, DebugContactRadius, 12, FColor::Red, false, -1.f, 0, 1.f);

		// The tether, from where the effector really is to where it is being drawn. Without it the offset
		// would be indistinguishable from a real 10cm of separation, and the whole point of drawing this
		// is to stop guessing.
		DrawDebugLine(GetWorld(), TargetWorld, TargetDrawn, FColor(90, 90, 90), false, -1.f, 0, 1.f);

		// The true gap: what the solver still owes after doing whatever it did this frame. Zero length -
		// nothing drawn - is the success case, not the failure one.
		DrawDebugLine(GetWorld(), ContactWorld, TargetWorld, FColor::Orange, false, -1.f, 0, 2.f);
	}

	if (bDrawDebugIK && GEngine)
	{
		// Reporting what the rig is actually handed. "held" is how far weapon_contact is being asked to
		// move, and that is the whole of the effect - it was not visible anywhere before, which is how a
		// chain doing nothing could keep looking plausible. The overrun column is gone with the query
		// that filled it.
		GEngine->AddOnScreenDebugMessage(reinterpret_cast<uint64>(this), 0.f,
			bIsBladeBlocked ? FColor::Green : FColor::Silver,
			FString::Printf(TEXT("[IK]%s %s | held %.1f cm | alpha %.2f | bound %d"),
				bForceTestRotation ? TEXT(" TEST") : TEXT(""),
				*GetNameSafe(OwnerCharacter.Get()),
				(WeaponContactTarget - WeaponContactPoint).Size(),
				WeaponBlockAlpha,
				bIsBladeBlocked ? 1 : 0));
	}
#endif
}
