// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"
#include "Components/SphereComponent.h"
#include "Components/CapsuleComponent.h"
#include "Components/BoxComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "HexenUtils.h"
#include "Engine/NetSerialization.h"
#include "HexenCollisionComponent.generated.h"

/**
 * Base class for melee collision volumes (weapon blades, body hitboxes).
 *
 * Detection is the engine's own overlap events - OnComponentBeginOverlap / OnComponentEndOverlap on
 * CollisionObject. Begin turns the mechanism on, End turns it off, and nothing in between samples
 * anything. That is the whole of it, on purpose: the swept/MTD machinery this replaced was correct in
 * more cases but had four interacting sub-systems, and a fault anywhere in it looked the same from the
 * outside as a fault anywhere else. A mechanism with two edges and no interior can be read straight off
 * a log.
 *
 * What that costs is stated plainly rather than worked around: overlap events have no sub-steps, so a
 * blade crossing another one entirely inside a single tick raises no event at all. At 17 m/s a 33ms tick
 * covers 56cm, which is most of a blade. The parked sweep below is what covered that, and it is kept
 * against the day it is wanted back - see RunLegacySweptDetection() and UpdatePenetration().
 *
 * Events only act on the server (HasAuthority) and only while bIsTracing is true. For a weapon that
 * means the whole time it's equipped - deliberately NOT just during attack animations, since a blade
 * held in a guard has to cover its line and be struck by an incoming attack.
 */
UCLASS(Abstract)
class UHexenCollisionComponent : public USceneComponent
{
    GENERATED_BODY()

public:
    UPROPERTY(BlueprintReadWrite, EditAnywhere, Category = "DamageCollision")
    EFdlCollisionShape CollisionShape = EFdlCollisionShape::None;

    /**
     * The actual query shape, built to match CollisionShape.
     *
     * Transient on purpose: it is rebuilt from scratch in OnRegister() every time this component comes
     * up, rather than being saved into the asset. Serialising a sub-object that was spawned by an
     * editor-only PostEditChangeProperty is what made the shape survive until the editor was restarted
     * and then quietly vanish - and a component that only exists if you happened to touch a dropdown is
     * not something the rest of the system can rely on.
     */
    UPROPERTY(Transient)
    UPrimitiveComponent* CollisionObject = nullptr;

    // Size of CollisionObject - the ONLY thing that actually matters for detection, since the sweep in
    // TickComponent traces with whatever shape/size CollisionObject currently has. Edit these directly
    // instead of having to find and select the auto-created SphereCollision/CapsuleCollision/BoxCollision
    // sub-component in the component hierarchy. Only the one matching CollisionShape does anything.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DamageCollision", meta = (EditCondition = "CollisionShape == EFdlCollisionShape::Sphere", EditConditionHides))
    float SphereRadius = 50.f;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DamageCollision", meta = (EditCondition = "CollisionShape == EFdlCollisionShape::Capsule", EditConditionHides))
    float CapsuleRadius = 15.f;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DamageCollision", meta = (EditCondition = "CollisionShape == EFdlCollisionShape::Capsule", EditConditionHides))
    float CapsuleHalfHeight = 50.f;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DamageCollision", meta = (EditCondition = "CollisionShape == EFdlCollisionShape::Box", EditConditionHides))
    FVector BoxExtent = FVector(50.f, 50.f, 5.f);

public:
    /**
     * Ceiling on how many pieces one frame's motion is swept in.
     *
     * The sweep walks the frame in steps no longer than this volume's own thickness, so nothing
     * thinner than it can be stepped over. A blade at fighting speed covers 40-60cm in a tick against
     * a capsule a couple of centimetres thick, which is both where the step count comes from and where
     * the cost does, so this caps it. Lowering it below what the speed asks for lets tunnelling back
     * in; raising it buys nothing once the steps are already shorter than the shape.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DamageCollision", meta = (ClampMin = "1", ClampMax = "64"))
    int32 MaxSweepSubSteps = 32;

    /**
     * Minimum relative impact speed (m/s) for a contact to count as a hit at all.
     *
     * This - not an attack-animation window - is what stops a blade from re-registering every tick:
     * two blades resting against each other, or a weapon brushing someone while walking, have
     * (near-)zero relative speed and so produce nothing, which falls straight out of the same physics
     * the damage model already uses. It's also what lets the blade stay "live" while the fighter is
     * merely standing in a guard, so a guard actually covers its line instead of only mattering mid-swing.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DamageCollision")
    float MinImpactSpeed = 1.f;

    /** After registering a hit on an actor, that actor is ignored for this many seconds, so a single continuous contact can't machine-gun hits. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DamageCollision")
    float ReHitDelay = 0.25f;

    /** Draws the swept volume every tick and logs what the sweep found (and why anything found was discarded). Server-side only, since that's where tracing happens. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DamageCollision|Debug")
    bool bDrawDebugTrace = false;

    /**
     * One compact line per tick with where the volume is and how far it moved since the last one.
     * Separate from bDrawDebugTrace because this is for reading afterwards, not watching live: what it
     * answers is whether the animation is outrunning the correction, which needs the whole trajectory
     * frame by frame rather than a note at the moments something was detected.
     *
     * Server only - that is where the trace and the correction are decided.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DamageCollision|Debug")
    bool bLogTrajectory = false;

    /**
     * What the volume is drawn in while nothing is touching it, and what it turns while something is.
     *
     * Painted onto the shape component itself rather than drawn as debug lines on top of it, so it
     * costs nothing per frame, needs no debug flag turned on, and cannot disagree with the shape being
     * queried - it IS that shape. Which makes it the cheapest possible answer to the one question this
     * rewrite hangs on: did the overlap event fire at all. If the capsules cross and stay yellow, the
     * mechanism is never being told, and nothing downstream of that is worth looking at yet.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DamageCollision|Debug")
    FColor ClearShapeColor = FColor::Yellow;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DamageCollision|Debug")
    FColor ContactShapeColor = FColor::Red;

protected:
    UPROPERTY()
    FTransform LastTransform;
    float LastDeltaTime = 0.f;

    /** Per-actor world-time at which that actor may be hit again by this volume. See ReHitDelay. */
    TMap<TWeakObjectPtr<AActor>, float> HitCooldownEndTimes;

    /** Whether the sweep is currently active. A weapon turns this on for as long as it's equipped, not just while attacking - see MinImpactSpeed. */
    UPROPERTY(BlueprintReadOnly, Category = "DamageCollision")
    bool bIsTracing = false;

    /** Velocity of CollisionObject computed from the last sweep, in cm/s, so other components involved in the same hit don't have to redo the math. */
    UPROPERTY(BlueprintReadOnly, Category = "DamageCollision")
    FVector LastComputedVelocity = FVector::ZeroVector;

    /**
     * Outward normal at the current contact - the direction this volume is being pushed away along.
     * Zero when nothing is touching.
     *
     * Kept because a bind resolves along the contact, not along either blade s travel: a reaction acts
     * normal to the surfaces that met. That is what lets a glancing strike slide off down the other
     * blade instead of stopping dead against it.
     */
    UPROPERTY(BlueprintReadOnly, Category = "DamageCollision")
    FVector LastContactNormal = FVector::ZeroVector;

    /**
     * Where on this volume the current contact sits, in world space. Zero when nothing is touching.
     *
     * Refreshed every tick of contact rather than once per registered hit, because blades slide along
     * one another while bound: the point that was struck first stops being the point being pressed
     * a moment later, and it is the distance from the hand that decides the leverage.
     */
    UPROPERTY(BlueprintReadOnly, Category = "DamageCollision")
    FVector LastContactPoint = FVector::ZeroVector;

    /** Where PenetrationVector's current value came from, for the trajectory log. */
    enum class ECorrectionSource : uint8 { None, MinimumTranslation, Swept, StartPenetrating };
    ECorrectionSource LastCorrectionSource = ECorrectionSource::None;

    /** How many pieces last frame's motion was swept in - 1 means the shape barely moved. */
    int32 LastSweepSteps = 0;

    /**
     * Frame on which another volume wrote its half of a shared contact into this one.
     *
     * Detection is not symmetric: a fast blade sweeping through a near-stationary one finds the
     * crossing, while the stationary one finds nothing at all - its own sweep is a query in place, and
     * MTD needs an intersection that still exists at the end of the frame, which a blade that passed
     * clean through no longer has. A bind is mutual whether or not both sides can see it, so whichever
     * side does see it fills in the other, and this stamp keeps UpdatePenetration from wiping that out
     * when the other component ticks afterwards.
     */
    uint64 ContactStampFrame = 0;

public:
    /**
     * World-space vector this volume would have to move along to stop intersecting whatever it's
     * currently inside of - direction times depth, zero when free. This is the continuous half of the
     * system: unlike the discrete hit events below it's recomputed from scratch every tick out of the
     * current pose, which is what a constraint needs (a blade doesn't stop being blocked just because
     * the "hit" already fired). Feed it to an IK solver to push the arm back out, and to movement code
     * for whatever the skeleton couldn't absorb.
     *
     * Computed on the server and replicated down, never derived locally: clients would each reach a
     * slightly different answer from a slightly different pose, and a fighter seeing themselves block
     * something the server let through is worse than any latency. Cheap to send - it's one quantized
     * vector, and it only changes at all while blades are actually touching.
     */
    UPROPERTY(Replicated, BlueprintReadOnly, Category = "DamageCollision")
    FVector_NetQuantize100 PenetrationVector;

    /** The volume PenetrationVector is measured against. Server-side only - clients receive the vector, not what produced it. */
    UPROPERTY(BlueprintReadOnly, Category = "DamageCollision")
    TWeakObjectPtr<UHexenCollisionComponent> PenetratingAgainst;

protected:

public:
    UHexenCollisionComponent();
    virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;
    virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

    FTransform GetLastTransform() const { return LastTransform; }
    float GetLastDeltaTime() const { return LastDeltaTime; }
    FVector GetLastComputedVelocity() const { return LastComputedVelocity; }

    /** Whether this volume recently hit Actor and is still within ReHitDelay of that hit. */
    UFUNCTION(BlueprintCallable, Category = "DamageCollision")
    bool IsActorOnHitCooldown(AActor* Actor) const;

    /** Starts sweeping. A weapon calls this once when equipped and keeps tracing until unequipped - it is deliberately NOT tied to an attack animation, so a blade held in a guard still blocks. */
    UFUNCTION(BlueprintCallable, Category = "DamageCollision")
    virtual void StartTrace();

    /** Stops sweeping - for sheathing/disarming, not for the end of a swing. */
    UFUNCTION(BlueprintCallable, Category = "DamageCollision")
    virtual void StopTrace();

    /** The skeletal mesh whose pose places this volume, found once at BeginPlay. Null only if the owner chain has none. */
    USkeletalMeshComponent* GetDrivingMesh() const { return DrivingMesh.Get(); }

protected:
    /**
     * Bound to CollisionObject's overlap delegates. Not virtual: these do the filtering every subclass
     * would otherwise repeat - is the other shape one of ours, and is it the same fighter's own gear -
     * and then hand the result to the virtuals below. Dynamic delegates dispatch by name through
     * ProcessEvent, and keeping the bound function plain keeps that indirection out of the way.
     */
    UFUNCTION()
    void HandleShapeBeginOverlap(UPrimitiveComponent* OverlappedComponent, AActor* OtherActor, UPrimitiveComponent* OtherComp, int32 OtherBodyIndex, bool bFromSweep, const FHitResult& SweepResult);

    UFUNCTION()
    void HandleShapeEndOverlap(UPrimitiveComponent* OverlappedComponent, AActor* OtherActor, UPrimitiveComponent* OtherComp, int32 OtherBodyIndex);

    /**
     * Every other Hexen volume currently inside this one.
     *
     * Kept on every machine, not just the server, and updated before the authority check the gameplay
     * half sits behind - the colour is for whoever is looking at the screen, and in PIE that is usually
     * the client window. A set rather than a counter so a repeated Begin cannot leave the volume stuck
     * red, which is exactly the kind of small lie a debug view must not be able to tell.
     */
    TSet<TWeakObjectPtr<UHexenCollisionComponent>> OverlappingVolumes;

    /** Repaints CollisionObject from OverlappingVolumes, dropping any partner that has gone away. */
    void RefreshVolumeColor();

    /** Two Hexen volumes have just started touching. Server only, and only while bIsTracing. */
    virtual void OnHexenOverlapBegin(UHexenCollisionComponent* OtherVolume, UPrimitiveComponent* OtherShape) {}

    /** They have stopped. Guaranteed to follow every Begin this component saw, including when the owner is destroyed. */
    virtual void OnHexenOverlapEnd(UHexenCollisionComponent* OtherVolume, UPrimitiveComponent* OtherShape) {}

    /**
     * Where this volume and another FIRST touched, in world space, found by rewinding the tick that has
     * just run until their surfaces are exactly in contact.
     *
     * The rewind is the whole point. An overlap event is raised after the pose has been evaluated, by
     * which time a blade at fighting speed has crossed half a metre and is deep inside the other one -
     * so asking where the shapes touch in the pose that raised the event asks about a moment at which
     * they are not touching but interpenetrating, and any answer is a point somewhere in the middle of a
     * large intersection. Walking back to the crossing gives the place the blades actually met, which is
     * both where the bind should be levered about and where the blade should be stopped.
     *
     * Pure geometry on two line segments and two radii, with no query behind it, so nothing here drags
     * the physics scene back in. OutRewindDistance reports how far the answer moved by rewinding, which
     * is a direct measure of how much of the contact one tick swallowed.
     *
     * Returns false only if either shape is missing.
     */
    bool ComputeFirstTouchPoint(const UHexenCollisionComponent* OtherVolume, const UPrimitiveComponent* OtherShape, FVector& OutWorldPoint, float& OutRewindDistance) const;

public:

public:
    /** Rebuilds CollisionObject to match CollisionShape (and configures its collision settings). Runs on registration, and again in-editor whenever CollisionShape changes. */
    virtual void OnRegister() override;

protected:
    virtual void BeginPlay() override;

    /** The skeletal mesh whose pose ultimately places this volume - the wielder's, for a weapon. Used to order this component's tick after that pose is evaluated. */
    USkeletalMeshComponent* FindDrivingMesh() const;

    /** What FindDrivingMesh() answered, kept so per-tick code doesn't walk the ownership chain again. */
    TWeakObjectPtr<USkeletalMeshComponent> DrivingMesh;

    /**
     * Re-runs FindDrivingMesh().
     *
     * Needed because the answer changes as ownership is established: a weapon spawned and then given an
     * owner resolves to its own mesh at BeginPlay and to the wielder's only afterwards, and the wielder's
     * is the one that matters. Called again when a contact begins, by which point a weapon in someone's
     * hand certainly has an owner.
     */
    void RefreshDrivingMesh();

    /**
     * PARKED. The swept detection that used to drive everything, kept whole and never called.
     *
     * What it did: walked the frame from LastTransform to the current one in sub-steps no longer than
     * the shape's own thickness, slerping rotation alongside so the trace followed the arc of a swing
     * instead of cutting its chord, and took the first sub-step that touched anything as the real moment
     * of contact. That is what let it catch a blade moving 56cm in a tick against a capsule 15cm thick,
     * which no discrete overlap check can do. It also mirrored each contact onto the other volume,
     * because detection is not symmetric: a fast blade sweeping through a near-stationary one finds the
     * crossing while the stationary one finds nothing at all.
     *
     * Why it is off: it was correct and unreadable at the same time. Sub-stepping, MTD, the swept
     * correction and the bind servo each fed the next, so a wrong number at the end could have come from
     * any of them, and every fix had to be judged through three layers of other behaviour. The overlap
     * mechanism replacing it is worse at fast strikes and can be understood from one log line.
     *
     * When to bring it back: when blades visibly pass through each other at speed while the log shows no
     * BeginOverlap at all - that is tunnelling, and it is the one thing this fixes and overlap cannot.
     * Un-comment the two calls in TickComponent, and set the channel response in EnsureCollisionObject()
     * back to ECR_Block: a sweep only reports a usable ImpactNormal for a blocking hit, which is what the
     * whole deflection math is built on.
     */
    void RunLegacySweptDetection();

    /** Creates CollisionObject if it's missing or is the wrong shape, then sizes and configures it. Safe to call repeatedly - it does nothing when the existing shape already matches. */
    virtual void EnsureCollisionObject();

    /** Pushes SphereRadius/CapsuleRadius&HalfHeight/BoxExtent onto whichever shape CollisionObject currently is. Called when it's built, and again whenever one of those size properties is edited. */
    virtual void ApplyShapeSize();

    /**
     * Whether this component needs to keep ticking even outside an active trace window (e.g. a
     * weapon animating a cosmetic deflection decay). False by default, so a passive body hitbox -
     * which never calls StartTrace() at all - never ticks and costs nothing, instead of every
     * hitbox on every character polling "am I tracing?" every frame for nothing.
     */
    virtual bool NeedsContinuousTick() const { return false; }

    /** Builds the FCollisionShape matching CollisionObject, for use in sweeps. Virtual so a subclass can trace with a different shape than it renders/edits with. */
    virtual FCollisionShape MakeSweepShape() const;

    /** Called once per hit found by the sweep, server-side only. Base implementation does nothing - override in subclasses to apply damage/deflection. */
    virtual void OnHexenHit(const FHitResult& Hit, const FVector& RelativeVelocity);

    /**
     * PARKED alongside RunLegacySweptDetection(), and wanted back before this one.
     *
     * Recomputes PenetrationVector against any Hexen volume currently intersecting this one, using the
     * physics scene's minimum-translation-distance query - direction and depth of the shortest way out
     * of the overlap, re-measured from the shapes every frame, so it has nothing latched and cannot
     * drift. That is the number a bind needs to know how hard to push, and it is exactly what the
     * current mechanism does without: with this off, PenetrationVector stays zero, blades do not push
     * each other apart, and a contact can only freeze them.
     *
     * Bring it back first when it is time to move from "the blades stop" to "the blades resolve".
     */
    virtual void UpdatePenetration();

#if !UE_BUILD_SHIPPING
    /** Draws the volume once, at one place, in whatever shape CollisionObject currently is. */
    void DrawDebugVolume(const FVector& Location, const FQuat& Rotation, const FColor& Color) const;
#endif

#if WITH_EDITOR
    virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif
};
