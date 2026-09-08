// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Animation/AnimInstance.h"
#include "HexenCombatAnimInstance.generated.h"

class AHexenhammerCharacter;

/**
 * Reads the owning character's active weapon's (purely cosmetic) UWeaponCollisionComponent::DeflectionOffset
 * every frame and exposes it as an IK target offset for the weapon hand - so a blade-vs-blade deflection
 * visibly bends the arm instead of just leaving the weapon mesh clipping through whatever it hit.
 *
 * All the actual decision-making (impact normal, mass ratio, spring-back timing) lives in C++
 * (UWeaponCollisionComponent), not here and not in a hand-built AnimGraph. That said, there is no way in
 * Unreal's animation pipeline to apply a bone correction without going through at least one AnimGraph
 * node - so drop a single stock "Two Bone IK" (or a lighter "Modify Bone" in additive/translation-only
 * mode, which is plenty for a small quick nudge) on the weapon hand bone in the Animation Blueprint,
 * reading WeaponHandIKOffset as its effector offset. No custom graph logic is needed beyond that one node.
 */
UCLASS()
class UHexenCombatAnimInstance : public UAnimInstance
{
    GENERATED_BODY()

public:
    /** Component-space offset for the weapon-hand bone, driven by the active weapon's deflection. Feed this into a Two Bone IK / Modify Bone node in the AnimGraph. */
    UPROPERTY(BlueprintReadOnly, Category = "Combat|IK")
    FVector WeaponHandIKOffset = FVector::ZeroVector;

    /**
     * World-space vector the blade would have to travel to stop intersecting whatever it's blocked
     * against; zero when nothing is in the way. Unlike WeaponHandIKOffset (a one-shot impulse that
     * decays on its own), this reflects the current pose every frame and only clears when the blades
     * actually separate - which is what makes a block hold instead of springing back.
     *
     * Drive a Full Body IK effector on the weapon hand with it: per-joint stiffness then decides how
     * much of the correction the wrist absorbs before it propagates to the forearm, the upper arm and
     * on up the chain. Whatever the skeleton still can't absorb is what movement code has to refuse.
     */
    UPROPERTY(BlueprintReadOnly, Category = "Combat|IK")
    FVector WeaponBlockCorrection = FVector::ZeroVector;

    /**
     * The part of the correction the skeleton was NOT asked to absorb, because it exceeded
     * MaxIKCorrection. This is the amount the swing has overrun its block by, and no amount of IK will
     * account for it: holding a block for a whole swing would need the correction to grow to the metre
     * or two the animation travels, while an arm can reach maybe half of one. Whatever shows up here
     * has to be taken out of the swing's progress and the character's movement instead.
     */
    UPROPERTY(BlueprintReadOnly, Category = "Combat|IK")
    FVector WeaponBlockOverflow = FVector::ZeroVector;

    /** How much correction the arm chain is asked to take before the rest spills into WeaponBlockOverflow. Roughly how far the hand can be displaced before the pose stops looking like a person. */
    UPROPERTY(EditDefaultsOnly, Category = "Combat|IK")
    float MaxIKCorrection = 25.f;

    /**
     * Where the blades are touching, in component space - the position the rig assigns to weaponBone
     * before solving, so the last link of the chain sits at the spot on the weapon that was actually
     * struck. Leverage falls out of that placement on its own: a contact near the tip is far from the
     * hand and moves a long way for a small turn, one near the guard barely moves at all.
     *
     * Taken from the contact itself rather than an authored socket, so weapon shape needs no setup - a
     * sword, a spear and a bent stick all report whatever part of themselves was hit.
     *
     * CAUTION when reading this back as a measurement, which it is not meant to be. It is derived from
     * the blade's transform as it stands when the collision component ticks, and that component ticks
     * after the mesh has been evaluated - so it already contains whatever the rig did last frame. A
     * solver that is doing its job therefore drives this TOWARDS WeaponContactTarget and holds it there,
     * and the two being equal says the solve succeeded, not that there was nothing to solve. It cannot
     * be used to ask "did the rig move the arm".
     */
    UPROPERTY(BlueprintReadOnly, Category = "Combat|IK")
    FVector WeaponContactPoint = FVector::ZeroVector;

    /**
     * The effector, in component space - where the IK is asked to take weaponBone, displacing hand_r,
     * the forearm, the upper arm and on up the chain by whatever it takes to get there.
     *
     * Frozen where the blades met and held in the fighter's own frame, so the swing running on underneath
     * does not drag it forward. That is the whole difference between a blade being held and a blade
     * merely trailing behind its own animation: a target built from the current pose plus an offset moves
     * with the pose, and the solver chases it forever without ever stopping anything.
     */
    UPROPERTY(BlueprintReadOnly, Category = "Combat|IK")
    FVector WeaponContactTarget = FVector::ZeroVector;

    /**
     * How much to turn the weapon hand because of the clash - a delta, identity when nothing is blocked.
     *
     * Deliberately a delta and not a finished target transform. An absolute target would have to be
     * built here from the hand's current transform, and the only one available on this side is last
     * frame's *evaluated* pose - which already contains this very correction. Feeding that back in makes
     * the arm hold whatever position the IK last put it in instead of returning to the animation. The rig
     * has the clean pre-IK pose, so it composes this delta onto that and the loop never forms.
     *
     * The blade is rigid in the hand, so the hand is the pivot: a blow landing out on the blade swings
     * the weapon about the grip rather than shoving the arm bodily. Leverage falls out of that on its
     * own - a hit near the tip is far from the pivot and needs barely any rotation to move a long way,
     * one near the guard needs a pronounced turn for the same displacement.
     */
    UPROPERTY(BlueprintReadOnly, Category = "Combat|IK")
    FQuat WeaponHandDeltaRotation = FQuat::Identity;

    /** Bone the weapon is held in - the pivot the blade swings about. */
    UPROPERTY(EditDefaultsOnly, Category = "Combat|IK")
    FName WeaponHandBoneName = FName("hand_r");

    /** True while the blade is intersecting something. Useful for Blueprint logic and state machine transitions; for driving the IK itself use WeaponBlockAlpha instead. */
    UPROPERTY(BlueprintReadOnly, Category = "Combat|IK")
    bool bIsBladeBlocked = false;

    /**
     * bIsBladeBlocked as a 0..1 value for the Control Rig / solver alpha, eased in and out rather than
     * snapped: blades meet on a single frame, and switching a full-strength IK solver on that abruptly
     * makes the arm visibly jump. Also saves having to convert a bool to a float in the AnimGraph,
     * which Blueprint won't do implicitly.
     */
    UPROPERTY(BlueprintReadOnly, Category = "Combat|IK")
    float WeaponBlockAlpha = 0.f;

    /** How fast WeaponBlockAlpha eases towards its target. Higher is snappier; too high and you're back to a visible pop. */
    UPROPERTY(EditDefaultsOnly, Category = "Combat|IK")
    float BlockAlphaInterpSpeed = 12.f;

    /**
     * Prints what this anim instance is actually feeding the rig each frame. The data has to survive a
     * long chain - server query, replication, weapon lookup, space conversion - and this says which end
     * of it a problem is on: values here but no movement means the rig or the AnimGraph wiring, no
     * values here means something upstream of the AnimGraph.
     */
    UPROPERTY(EditDefaultsOnly, Category = "Combat|IK|Debug")
    bool bDrawDebugIK = false;

    /**
     * Ignores collision entirely and feeds the rig TestRotation, to answer "is the rig wired up right"
     * without needing a clash to happen. Arm turns with this on: everything from the AnimGraph down is
     * fine and the fault is further up. Arm does not turn: nothing upstream could ever have shown up.
     */
    UPROPERTY(EditDefaultsOnly, Category = "Combat|IK|Debug")
    bool bForceTestRotation = false;

    /**
     * Radius of the two spheres, in cm. Yellow is where weaponBone is being placed, red is the effector
     * the solver is asked to take it to.
     */
    UPROPERTY(EditDefaultsOnly, Category = "Combat|IK|Debug")
    float DebugContactRadius = 4.f;

    /**
     * A world-space lie, told on purpose: the red sphere is drawn this far from where the effector
     * actually is, so the two can be told apart when they are in the same place - which, since
     * WeaponContactPoint is read back after the rig has posed the blade, is what a solve that WORKED
     * looks like.
     *
     * Because it is a lie, do not measure distances off these two spheres. What the effector's real
     * position is stays drawn: the thin grey tether runs from there up to the displaced sphere, and the
     * orange line is the true gap between placement and effector. When that orange line has length, the
     * solver owes something; when it has none, the tether is all that is left and the two are genuinely
     * on top of each other.
     *
     * Set to zero to draw everything honestly and lose the ability to see two balls.
     */
    UPROPERTY(EditDefaultsOnly, Category = "Combat|IK|Debug")
    FVector DebugContactSeparation = FVector(0.f, 0.f, 10.f);

    /** The rotation bForceTestRotation feeds in. 45 degrees of yaw is large enough to be unmissable. */
    UPROPERTY(EditDefaultsOnly, Category = "Combat|IK|Debug")
    FRotator TestRotation = FRotator(0.f, 45.f, 0.f);

    /**
     * Translation half of the same test. Driven alongside TestRotation because the rig may consume
     * either - a position offset for the effector, or a rotation about the grip - and a test that
     * only fills one of them proves nothing when the rig happens to read the other.
     */
    UPROPERTY(EditDefaultsOnly, Category = "Combat|IK|Debug")
    FVector TestCorrection = FVector(0.f, 0.f, 30.f);

protected:
    UPROPERTY()
    TWeakObjectPtr<AHexenhammerCharacter> OwnerCharacter;

    virtual void NativeInitializeAnimation() override;
    virtual void NativeUpdateAnimation(float DeltaSeconds) override;

    /** See bForceTestRotation. */
    void ApplyTestOverride();
};
