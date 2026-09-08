// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"
#include "Components/SphereComponent.h"
#include "Components/CapsuleComponent.h"
#include "Components/BoxComponent.h"
#include "BodyCollisionComponent.h"
#include "HexenCollisionComponent.h"
#include "HexenWeapon.h"
#include "HexenUtils.h"
#include "Engine/NetSerialization.h"
#include "WeaponCollisionComponent.generated.h"

/** Broadcast when this weapon's blade clashes with another weapon's blade. */
DECLARE_DYNAMIC_MULTICAST_DELEGATE_ThreeParams(FOnWeaponDeflected, AActor*, OtherWeaponOwner, FVector, DeflectionDirection, float, DeflectionStrength);
/** Broadcast when this weapon's swing is stopped by a blocking clash. Bind to pause/branch the attack Montage - the montage, not physics, is what actually stops the swing. */
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnWeaponBlocked, AActor*, BlockedByActor);

UCLASS(ClassGroup = (Custom), meta = (BlueprintSpawnableComponent))
class UWeaponCollisionComponent : public UHexenCollisionComponent
{
    GENERATED_BODY()
public:
    UPROPERTY(BlueprintReadWrite, EditAnywhere, Category = "DamageCollision")
    float Mass = 1.f;
    UPROPERTY(BlueprintReadWrite, EditAnywhere, Category = "DamageCollision")
    float Sharpness = 50.f;
    UPROPERTY(BlueprintReadWrite, EditAnywhere, Category = "DamageCollision")
    float Hardness = 50.f;

    UPROPERTY(BlueprintReadWrite, EditAnywhere, Category = "DamageCollision")
    bool IsDoubleEdged = false;

    /**
     * How firmly this blade is held to the pose the animation wants it in, expressed as the speed a
     * freely swung blade would need to carry the same energy.
     *
     * Every blade is always being pulled toward its animated pose, whether that pose is mid-swing or
     * standing in a guard - so this is not a defender's property, it applies to both sides of a bind.
     * It is what a guard resists with when the blade is not moving at all, and it is also what drags a
     * deflected strike back onto its line.
     *
     * A speed rather than an energy so it can be compared directly against the kinetic term without a
     * conversion factor, and so the number means something you can picture: at 10, a fighter holds their
     * blade about as firmly as a blade swung at 10 m/s pushes.
     *
     * A placeholder for now. It will come from the character's Strength once that exists - the same way
     * the kinetic term already does, via animation speed, without this component ever reading the stat.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DamageCollision")
    float HoldSpeed = 10.f;

    /**
     * How far this blade has to be pulled back off its animated path by the bind it is currently in.
     *
     * Recomputed from scratch every frame rather than integrated: the sweep already measures the whole
     * overrun in one go, and it measures it just as correctly at 20 m/s as at 2. Accumulating a velocity
     * difference instead needed many frames of contact to build up, and at speed there are only ever one
     * or two of those before the blades are past each other - which is why fast strikes used to sail
     * through while slow ones bound properly.
     *
     * Replicated because it is decided on the server, off contact data only the server has.
     */
    UPROPERTY(Replicated, BlueprintReadOnly, Category = "Deflection")
    FVector_NetQuantize100 DeflectionOffset;

    UPROPERTY(EditAnywhere, Category = "Deflection")
    float DeflectionRecoverySpeed = 6.f;

    /**
     * Scales the correction the bind applies. 1.0 means the blade is moved by exactly the divergence the
     * collision produces, which is what the model intends - lower it only to deliberately soften how much
     * a bind is allowed to overrule the animation, never to compensate for bouncing.
     */
    UPROPERTY(EditAnywhere, Category = "Deflection")
    float DeflectionScale = 1.f;

    /**
     * How long the bind keeps holding after the blades stop overlapping, in seconds.
     *
     * Not a fudge and not a softener - without it the mechanism cannot act at all, and the reason is the
     * order of a frame rather than anything about fencing.
     *
     * NativeUpdateAnimation runs at the start of the mesh's tick, BEFORE the pose is evaluated. Overlap
     * events fire after it, when the evaluated pose has moved the attached shapes. So on the frame two
     * blades meet, the alpha that hands the arm from the animation to the rig has already been decided,
     * and it was decided knowing nothing about the contact. The earliest the animation can be switched
     * off for those bones is the frame AFTER the touch - and a bind at fighting speed lasts one or two
     * frames, so with no hold the switch reliably arrives after there is anything left to switch it for.
     *
     * The timer refreshes for as long as the blades are still touching, so a real bind is bounded by the
     * blades coming apart and this only ever decides the tail. Long enough for three animation updates at
     * the rate the editor actually runs; too short and fast strikes go through untouched, too long and
     * the arm keeps being dragged after the blades have plainly separated.
     */
    UPROPERTY(EditAnywhere, Category = "Deflection", meta = (ClampMin = "0.0"))
    float BindHoldTime = 0.1f;

    /**
     * How readily the contact plane gives way, as a multiple of what the energy balance already says.
     *
     * 1 is the model taken straight: the plane retreats at the share of the closing speed the other
     * blade has earned, so an overwhelming blow sweeps it aside at nearly full speed and an even
     * contest barely moves it. Below 1 the blades hold each other more stubbornly than their energies
     * warrant; 0 makes every parry immovable and takes mal pare out of the game.
     */
    UPROPERTY(EditAnywhere, Category = "Deflection", meta = (ClampMin = "0.0"))
    float BindYieldScale = 1.f;

    /**
     * Ceiling on the displacement the bind may ask the pose for, in cm.
     *
     * The constraint is a servo, not a one-shot request: while the blade sits behind the plane it keeps
     * asking for more. That is what makes it self-correcting whatever the rig delivers, and also what
     * would let it wind up without end if the rig delivered nothing at all. A shoulder can move an arm
     * maybe this far, so past it the number has stopped describing anything a body could do.
     */
    UPROPERTY(EditAnywhere, Category = "Deflection", meta = (ClampMin = "0.0"))
    float MaxDeflectionOffset = 40.f;

    /**
     * How fast the contact normal is allowed to swing, in degrees per second.
     *
     * The plane's orientation comes from a query that resamples every frame, and two crossed blades
     * sliding on one another can hand back a normal that jumps between edges. Turning it at a limited
     * rate keeps the plane from snapping about between frames and taking the arm with it.
     */
    UPROPERTY(EditAnywhere, Category = "Deflection", meta = (ClampMin = "0.0"))
    float BindNormalTurnRate = 540.f;

    /**
     * How far clear of the plane, in cm, the blade must get before the bind is considered broken.
     *
     * Nonzero so that riding along the plane - which is most of what a bind is - does not keep dropping
     * and remaking the latch as the distance jitters around zero.
     */
    UPROPERTY(EditAnywhere, Category = "Deflection", meta = (ClampMin = "0.0"))
    float BindReleaseDistance = 15.f;

    /**
     * How far past the plane, in cm, counts as the parry having been beaten rather than merely losing.
     *
     * Past this the pin is further from the blade than the arm was able to drag it, and going on asking
     * only produces the metre-deep grind the logs were full of - the correction pinned at its ceiling
     * for a second at a time with nothing ever resolving. Letting go is what a failed parry looks like:
     * the blade carries on and the hit lands. Should sit above the reach the arm can actually deliver in
     * one frame, or honest binds get dropped as failures.
     */
    UPROPERTY(EditAnywhere, Category = "Deflection", meta = (ClampMin = "0.0"))
    float BindBreakDistance = 30.f;

public:
    /**
     * Where the blades actually met, in world space, as reported by the sweep.
     *
     * Taken from the contact itself rather than from an authored "tip" socket, which means weapon shape
     * needs no setup at all - a sword, a spear and a bent stick all report whatever point of themselves
     * happened to be struck. It also means a hit near the tip and a hit near the grip are naturally
     * different, since they sit at different distances from the hand.
     */
    UPROPERTY(Replicated, BlueprintReadOnly, Category = "Deflection")
    FVector_NetQuantize100 BladeContactPoint;

    /**
     * Where the bound blade is being held, in world space - the point the arm is dragged back to.
     *
     * Frozen at the moment the blades touched and not recomputed after: this mechanism does not know how
     * deep they are in one another and does not try to resolve it, it only refuses to let the contact
     * point travel any further. That is the entire behaviour, and it is deliberately the least that can
     * still be called working.
     *
     * The freeze is held in the wielder's own frame rather than the world's - see BindTargetMeshLocal -
     * so two fighters can walk while bound without dragging their blades out of each other, and republished
     * as a world point each tick because that is the space the AnimInstance and every consumer already
     * work in. What it is emphatically NOT anchored to is the animation: the swing running on underneath
     * moves the contact point and does not move this, and the distance between them is the block.
     */
    UPROPERTY(Replicated, BlueprintReadOnly, Category = "Deflection")
    FVector_NetQuantize100 BindTargetPoint;

    /**
     * The mechanism, in one bit: true from BeginOverlap with another blade until EndOverlap, false the
     * rest of the time.
     *
     * Everything downstream keys off this and nothing else - the rig target, and the alpha that hands the
     * arm from the animation to the rig and back. There is no timer, no hold, no hysteresis and no
     * measurement that could disagree with it, which is the point: when a bind starts or ends at the
     * wrong moment there is exactly one place to look.
     */
    UPROPERTY(Replicated, BlueprintReadOnly, Category = "Deflection")
    bool bBindTargetValid = false;

public:

    /** Server-side. Bind to trigger stagger/parry montages, VFX, sound, etc. */
    UPROPERTY(BlueprintAssignable, Category = "Deflection")
    FOnWeaponDeflected OnWeaponDeflected;

    /** Server-side. Bind to pause/branch the attack Montage when this weapon's swing gets stopped. */
    UPROPERTY(BlueprintAssignable, Category = "Deflection")
    FOnWeaponBlocked OnWeaponBlocked;

protected:
    UPROPERTY()
    AHexenWeapon* WeaponActor = nullptr;

    /** The blade this one is bound to, from BeginOverlap until that same blade's EndOverlap. Null the rest of the time. */
    UPROPERTY()
    TWeakObjectPtr<UWeaponCollisionComponent> BoundPartner;

    /**
     * Where the blade is being held, in the wielder's skeletal mesh component space.
     *
     * Server-side; BindTargetPoint is the replicated world version of it. The choice of frame is the only
     * piece of judgement in the whole mechanism, and it is between two wrong answers: frozen in the world,
     * a fighter who walks leaves their blade behind; frozen to the blade, nothing is held at all. The
     * wielder's frame is right for the case that matters - the fight standing still or nearly so - and
     * wrong only in that a fighter can still walk a bind apart, which reads as them disengaging.
     */
    FVector BindTargetMeshLocal = FVector::ZeroVector;

    /**
     * How many ticks the current bind has lasted, and the widest the solver ever fell behind during it.
     *
     * These two exist because the debug spheres cannot answer the question on their own. The contact
     * point is read off the blade after the rig has posed it, so a solver that is working holds it on
     * top of the target and the two draw as one ball - which looks exactly like a contact that was never
     * acted on. What tells them apart is here: a bind lasting one or two ticks never had time to
     * separate and the rig is not the suspect, while a long bind whose widest gap stayed at zero means
     * the blade really was held.
     */
    int32 BindTicks = 0;
    float BindMaxGap = 0.f;

    /** Seconds of BindHoldTime left before the bind is let go. Refreshed every tick the blades are still touching. */
    float BindHoldRemaining = 0.f;

    /**
     * Whether the blades are touching right now, as opposed to the bind still being held on the way out.
     *
     * The two are deliberately separate. bBindTargetValid is what everything downstream reads and it
     * covers both, because the arm has to stay handed to the rig through the tail; this one is only ever
     * about whether the timer is being refreshed or run down.
     */
    bool bPartnerOverlapping = false;

    /**
     * The contact plane: the surface this blade is not allowed to cross while the bind holds.
     *
     * Latched rather than rebuilt every frame, because a bind is a relationship that lasts - two blades
     * that have met stay met until one of them leaves - whereas the queries that find it come and go
     * with the sampling. The normal points out of the other blade, so a blade on the wrong side of the
     * plane has a negative distance along it.
     *
     * Held as a distance from the other blade rather than as a point in the world, for two reasons. It
     * has to move with the partner, or two fighters walking would drag their blades through each other;
     * and it must not be re-derived from where this blade currently is, or the plane would simply
     * follow the blade in and hold nothing. Once latched, the only thing that moves it is yielding.
     */
    bool bBindLatched = false;
    float BindSeparation = 0.f;
    FVector BindPlaneNormal = FVector::ZeroVector;

    /** The blade the plane was latched against, so a bind that changes partner is measured afresh. */
    TWeakObjectPtr<UWeaponCollisionComponent> LatchedAgainst;

    /** Last resolved share and closing speed, kept so a held frame can go on yielding without a fresh measurement. */
    float BindResistFraction = 0.f;
    float BindApproachSpeed = 0.f;

    /**
     * Where the contact sits on THIS blade, in its own local space, refreshed on every frame the sweep
     * sees it. Only the blade's own shape is latched here, never a place in the world or on the other
     * weapon: the point two blades touch at slides along both of them as they wind, and holding it still
     * against the partner would weld them there and stop the sliding that a bind is made of.
     */
    FVector BindLocalContact = FVector::ZeroVector;

    /** Overrun measured on the previous bind frame, to see how much of the last correction the pose actually took. */
    float PreviousOverrun = 0.f;

    /** Magnitude of the correction handed out on the previous bind frame. */
    float PreviousAsked = 0.f;

public:
    UWeaponCollisionComponent();
    virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;
    virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

protected:
    virtual void BeginPlay() override;
    virtual void OnHexenHit(const FHitResult& Hit, const FVector& RelativeVelocity) override;

    /** Blades have touched: freeze the contact and hand the arm to the rig. */
    virtual void OnHexenOverlapBegin(UHexenCollisionComponent* OtherVolume, UPrimitiveComponent* OtherShape) override;

    /** They have come apart: let go and hand the arm back to the animation. */
    virtual void OnHexenOverlapEnd(UHexenCollisionComponent* OtherVolume, UPrimitiveComponent* OtherShape) override;

    /** Drops the bind. One place, because EndOverlap is not the only way one can end - a partner can also simply stop existing. */
    void ReleaseBind();

    /**
     * PARKED, along with UHexenCollisionComponent::RunLegacySweptDetection() and UpdatePenetration(),
     * which it cannot work without. Kept whole and never called.
     *
     * What it did, in the order the frame ran it:
     *  - Split the contact between the two fighters by an energy balance - each side's mass times its
     *    speed squared plus a HoldSpeed term standing for how firmly the pose is held. The share that
     *    fell out (BindResistFraction) is what made mal pare cost no special case: a blow far outweighing
     *    the other side's hold drove the share towards zero and ploughed on through, an even contest gave
     *    a half and the blades held each other, and a parry swung INTO the strike added its own kinetic
     *    term and resisted harder than standing would.
     *  - Latched a contact plane and let it yield at that share of the closing speed, so a strong blow
     *    drove a weak parry back over several frames visibly instead of teleporting.
     *  - Ran a servo against that plane, reading where the blade actually ended up - which already
     *    contained however much of last frame's correction the rig chose to deliver, so it stayed honest
     *    without ever needing to see inside the rig.
     *  - Placed the rig's target at the contact plus the measured penetration times that share, so the
     *    two blades between them gave up exactly the overlap and no more, leaving sliding along the
     *    blades - the winding and binding that a bind is actually made of - untouched.
     *
     * Why it is off: every one of those fed the next, so a wrong number at the end could have come from
     * any of them. By the last logs the plane had drifted clean away from the geometry - reporting the
     * blade 3cm clear while the shapes said 29cm deep - and there was no way to tell from the outside
     * whether that was the plane, the share, the servo or the rig. What replaces it holds no state at all
     * beyond one frozen point and one bool.
     *
     * Bring it back a piece at a time and not in one go: UpdatePenetration() first, so the target can
     * push the blades apart by a measured amount instead of only freezing them; then the energy split,
     * which is the part actually worth having; the plane and its servo last, if at all.
     */
    void TickBindServo_Parked(float DeltaTime);

    /** A weapon needs to keep ticking between swings too, to spring DeflectionOffset back to zero. There are only ever a handful of weapons active in a session, so this costs nothing worth worrying about - unlike ticking every body hitbox on every character. */
    virtual bool NeedsContinuousTick() const override { return true; }

    /** Blade-vs-blade: no damage, just an analytic (non-physics) deflection applied to both sides. */
    void ResolveWeaponClash(UWeaponCollisionComponent* OtherWeapon, const FHitResult& Hit, const FVector& RelativeVelocity);
    /** Blade-vs-body: the actual damage calculation, from relative velocity/mass/sharpness rather than a fixed number. */
    void ResolveBodyHit(UBodyCollisionComponent* OtherBody, const FHitResult& Hit, const FVector& RelativeVelocity);
};
