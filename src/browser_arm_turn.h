#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <atomic>
#include <cmath>
#include <limits>
#include <algorithm>

// Exact PhysicalPhoneDisplay 1.5.9 only. The verified pose callback calls
// 0x5E40 at 0x46B0 to construct the arm rotation and 0x4A80 at 0x496F
// to apply the original camera-relative hand correction along the bone chain.
// Intercept those existing calls, leaving the original skeleton mapping and
// quaternion math intact. No game-level hook or on-disk changes are involved.
class BrowserArmTurn {
public:
    bool install(unsigned char* module) {
        base = module;
        if (!base || !matchesCall(ArmCall, ArmTarget) || !matchesCall(HandCall, HandTarget)) return false;
        arm = reinterpret_cast<ArmFn>(base + ArmTarget);
        hand = reinterpret_cast<HandFn>(base + HandTarget);
        trampoline = allocateNear(base);
        if (!trampoline) return false;
        writeJump(trampoline, reinterpret_cast<void*>(armHook));
        writeJump(trampoline + 16, reinterpret_cast<void*>(handHook));
        writeJump(trampoline + 32, reinterpret_cast<void*>(poseDispatch));
        DWORD protection = 0;
        if (!VirtualProtect(trampoline, 4096, PAGE_EXECUTE_READ, &protection)) { VirtualFree(trampoline,0,MEM_RELEASE); trampoline=nullptr; return false; }
        FlushInstructionCache(GetCurrentProcess(), trampoline, 48);
        instance = this;
        if (!patchCall(ArmCall, trampoline) || !patchCall(HandCall, trampoline + 16)) {
            restoreCall(ArmCall, ArmTarget, trampoline);
            restoreCall(HandCall, HandTarget, trampoline + 16);
            instance = nullptr; VirtualFree(trampoline,0,MEM_RELEASE); trampoline=nullptr; return false;
        }
        // Optional third call site is the phone DLL's post-animation dispatch.
        // If unavailable the original browser hooks still work independently.
        if (matchesCall(PoseCall,PoseTarget)) {
            originalPose=reinterpret_cast<PoseFn>(base+PoseTarget);
            dualInstalled=patchCall(PoseCall,trampoline+32);
        }
        return true;
    }
    void request(bool landscape) {
        desired.store(landscape, std::memory_order_release);
        if (landscape) active.store(true, std::memory_order_release);
    }
    int forearmStatus() const { return forearmResult.load(std::memory_order_relaxed); }
    void setTuning(float armRoll, float pitch, float yaw, float roll, float forearmBlend) {
        if (!std::isfinite(armRoll) || !std::isfinite(pitch) || !std::isfinite(yaw) ||
            !std::isfinite(roll) || !std::isfinite(forearmBlend)) return;
        assemblyRoll.store(std::clamp(armRoll,-30.0f,30.0f), std::memory_order_relaxed);
        facingPitch.store(std::clamp(pitch,-45.0f,45.0f), std::memory_order_relaxed);
        facingYaw.store(std::clamp(yaw,-45.0f,45.0f), std::memory_order_relaxed);
        facingRoll.store(std::clamp(roll,-30.0f,30.0f), std::memory_order_relaxed);
        forearmShare.store(std::clamp(forearmBlend,0.0f,1.0f), std::memory_order_relaxed);
    }
    void shutdown() {
        if (!trampoline || !base) return;
        if (dualInstalled) restoreCall(PoseCall,PoseTarget,trampoline+32);
        restoreCall(ArmCall, ArmTarget, trampoline);
        restoreCall(HandCall, HandTarget, trampoline + 16);
        // Existing animation callbacks may still be returning during shutdown;
        // retain the tiny trampoline until process exit.
    }
private:
    static constexpr size_t ArmCall=0x46B0, ArmTarget=0x5E40, HandCall=0x496F, HandTarget=0x4A80;
    using ArmFn = void* (*)(void*,float,float,float);
    using HandFn = void (*)(void*,void*,void*,const float*);
    unsigned char* base=nullptr;
    unsigned char* trampoline=nullptr;
    ArmFn arm=nullptr;
    HandFn hand=nullptr;
    std::atomic<bool> desired{false}, active{false};
    std::atomic<int> forearmResult{0};
    std::atomic<float> assemblyRoll{0}, facingPitch{0}, facingYaw{0}, facingRoll{0}, forearmShare{0.8f};
    inline static BrowserArmTurn* instance=nullptr;
    inline static thread_local float handRoll=0.0f;
    inline static thread_local float turnFraction=0.0f;
    static void* armHook(void* quaternion,float pitch,float yaw,float roll) {
        auto* self=instance;
        handRoll=0.0f;
        turnFraction=0.0f;
        if (self->active.load(std::memory_order_acquire)) {
            // Counterclockwise puts the physical buttons and the right-hand
            // grip on the right. Limit the shoulder turn to keep the elbow low.
            if (roll < 0.0f && roll >= -90.01f) {
                turnFraction = std::clamp(-roll/90.0f,0.0f,1.0f);
                handRoll = roll * 0.75f;
                roll -= handRoll;
                roll += self->assemblyRoll.load(std::memory_order_relaxed)*turnFraction;
            } else if (!self->desired.load(std::memory_order_acquire) && std::abs(roll)<0.05f) {
                self->active.store(false,std::memory_order_release);
            }
        }
        return self->arm(quaternion,pitch,yaw,roll);
    }
    static void handHook(void* transforms,void* mapping,void* orientation,const float* changes) {
        auto* self=instance;
        // The original function reads camera-relative hand pitch at +0xC and
        // roll at +0x10 and updates only the mapped hand bone quaternion.
        if (handRoll != 0.0f && changes) {
            const float remaining = handRoll;
            const float fraction = turnFraction;
            float adjusted[5]; std::memcpy(adjusted,changes,sizeof adjusted);
            adjusted[4] += remaining;
            handRoll=0.0f;
            ForearmPose pose{};
            const bool mapped = self->resolveForearm(transforms, mapping, pose);
            self->hand(transforms,mapping,orientation,adjusted);
            if (mapped) {
                const bool applied = pose.distribute(remaining,self->forearmShare.load(std::memory_order_relaxed));
                if (applied) self->forearmResult.store(1, std::memory_order_relaxed);
            } else if (self->forearmResult.load(std::memory_order_relaxed) == 0) {
                self->forearmResult.store(-1, std::memory_order_relaxed);
            }
            self->applyFacingTrim(transforms,mapping,orientation,fraction);
        } else self->hand(transforms,mapping,orientation,changes);
    }

    struct Vec3 {
        float x=0, y=0, z=0;
        Vec3 operator+(Vec3 b) const { return {x+b.x,y+b.y,z+b.z}; }
        Vec3 operator*(float s) const { return {x*s,y*s,z*s}; }
        float dot(Vec3 b) const { return x*b.x+y*b.y+z*b.z; }
        Vec3 cross(Vec3 b) const { return {y*b.z-z*b.y,z*b.x-x*b.z,x*b.y-y*b.x}; }
    };
    struct Quat {
        float x=0,y=0,z=0,w=1;
        Vec3 xyz() const { return {x,y,z}; }
        Quat inverse() const { return {-x,-y,-z,w}; }
        Quat operator*(Quat b) const {
            const Vec3 v = xyz()*b.w + b.xyz()*w + xyz().cross(b.xyz());
            return {v.x,v.y,v.z,w*b.w-xyz().dot(b.xyz())};
        }
        Vec3 rotate(Vec3 v) const {
            const Vec3 t=xyz().cross(v)*2;
            return v+t*w+xyz().cross(t);
        }
        bool normalize() {
            const float n=xyz().dot(xyz())+w*w;
            if (!std::isfinite(n) || n<0.8f || n>1.2f) return false;
            const float inv=1/std::sqrt(n);
            x*=inv; y*=inv; z*=inv; w*=inv;
            return true;
        }
    };
    struct BonePose {
        Vec3 translation;
        float translationPad;
        Quat rotation;
        Vec3 scale;
        float scalePad;
    };
    static_assert(sizeof(BonePose)==48 && offsetof(BonePose,rotation)==16);
    #include "pistol_pose.inl"
    struct ForearmPose {
        BonePose* forearm=nullptr;
        BonePose* wrist=nullptr;
        Quat beforeWrist, beforeForearm, parentPath;
        Vec3 axis;
        bool distribute(float roll,float blend) const {
            Quat wristCorrection = wrist->rotation;
            if (!wristCorrection.normalize()) return false;
            // Extract the component of the actual native wrist correction that
            // is a rotation about the elbow-to-wrist axis. Move that component
            // into the forearm, compensating at the hand so the phone keeps
            // exactly the original corrected orientation and wrist position.
            Quat delta = parentPath * wristCorrection * beforeWrist.inverse() * parentPath.inverse();
            if (!delta.normalize()) return false;
            if (delta.w < 0) delta={-delta.x,-delta.y,-delta.z,-delta.w};
            constexpr float radians = 3.14159265359f/180;
            const float maxHalfAngle = (std::min)(45.0f,std::abs(roll)*0.65f)*radians*0.5f;
            const float halfAngle = std::clamp(blend*std::atan2(delta.xyz().dot(axis),delta.w),-maxHalfAngle,maxHalfAngle);
            if (std::abs(halfAngle)<0.0001f) return false;
            const Vec3 v=axis*std::sin(halfAngle);
            const Quat twist{v.x,v.y,v.z,std::cos(halfAngle)};
            Quat nextForearm = beforeForearm * twist;
            Quat nextWrist = parentPath.inverse() * twist.inverse() * parentPath * wristCorrection;
            if (!nextForearm.normalize() || !nextWrist.normalize()) return false;
            forearm->rotation=nextForearm;
            wrist->rotation=nextWrist;
            return true;
        }
    };
    static constexpr uint64_t boneHash(const char* name) {
        uint64_t h=14695981039346656037ull;
        for (;*name;++name) { h^=static_cast<unsigned char>(*name); h*=1099511628211ull; }
        return h;
    }
    static bool readable(const void* address,size_t size) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!address || !VirtualQuery(address,&mbi,sizeof mbi) || mbi.State!=MEM_COMMIT ||
            (mbi.Protect&(PAGE_GUARD|PAGE_NOACCESS))) return false;
        const auto first=reinterpret_cast<uintptr_t>(address);
        const auto region=reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        return first>=region && size<=mbi.RegionSize && first-region<=mbi.RegionSize-size;
    }
    static bool unitScale(const BonePose& bone) {
        const auto s=bone.scale;
        return std::abs(s.x-1)<0.002f && std::abs(s.y-1)<0.002f && std::abs(s.z-1)<0.002f;
    }
    void applyFacingTrim(void* transforms,void* mapping,void* orientation,float fraction) const {
        const float pitch=facingPitch.load(std::memory_order_relaxed)*fraction;
        const float yaw=facingYaw.load(std::memory_order_relaxed)*fraction;
        const float roll=facingRoll.load(std::memory_order_relaxed)*fraction;
        if (std::abs(pitch)+std::abs(yaw)+std::abs(roll)<0.001f) return;
        constexpr int count=152;
        if (!transforms || !mapping || !orientation || *reinterpret_cast<const int*>(base+0x9E4C0)!=count) return;
        const int shoulder=*reinterpret_cast<const int*>(base+0x97000);
        const int wrist=*reinterpret_cast<const int*>(base+0x97008);
        if (wrist<0 || wrist>=count || shoulder<0 || shoulder>=count) return;
        const auto* parents=reinterpret_cast<const int16_t*>(base+0x9E4D0);
        const auto* mapped=static_cast<const int32_t*>(mapping);
        auto* bones=static_cast<BonePose*>(transforms);
        if (mapped[wrist]<0 || mapped[wrist]>=count) return;
        Quat parentPath{};
        int current=wrist;
        while (current!=shoulder) {
            const int parent=parents[current];
            if (parent<0 || parent>=current || mapped[parent]<0 || mapped[parent]>=count) return;
            if (parent!=shoulder) {
                Quat rotation=bones[mapped[parent]].rotation;
                if (!rotation.normalize()) return;
                parentPath=rotation*parentPath;
            }
            current=parent;
        }
        Quat camera{};
        std::memcpy(&camera,orientation,sizeof camera);
        if (!camera.normalize()) return;
        Quat transform=camera*parentPath;
        if (!transform.normalize()) return;
        // The original hand correction constructs an Euler quaternion with
        // 0x5E40 and conjugates it by this same camera-to-parent transform.
        Quat correction{};
        arm(&correction,pitch,yaw,roll);
        if (!correction.normalize()) return;
        auto& hand=bones[mapped[wrist]].rotation;
        Quat result=transform.inverse()*correction*transform*hand;
        if (result.normalize()) hand=result;
    }
    bool resolveForearm(void* transforms,void* mapping,ForearmPose& pose) const {
        // The exact 1.5.9 rig resolver (0x54A0) stores these fields.
        // Its hand-correction routine (0x4A80) uses the same parent array,
        // compact bone mapping and 48-byte local transforms. Only use an
        // explicitly named forearm on the original RightHand->RightShoulder path.
        constexpr int count=152;
        if (!transforms || !mapping || *reinterpret_cast<const int*>(base+0x9E4C0)!=count) return false;
        const int shoulder=*reinterpret_cast<const int*>(base+0x97000);
        const int wrist=*reinterpret_cast<const int*>(base+0x97008);
        if (wrist<0 || wrist>=count || shoulder<0 || shoulder>=count) return false;
        const auto* rig=*reinterpret_cast<unsigned char* const*>(base+0x9E4B0);
        if (!readable(rig,0x5c) || *reinterpret_cast<const int*>(rig+0x58)!=count) return false;
        const auto* names=*reinterpret_cast<const uint64_t* const*>(rig+0x50);
        if (!readable(names,count*sizeof(uint64_t)) || names[wrist]!=boneHash("RightHand") ||
            names[shoulder]!=boneHash("RightShoulder")) return false;
        const auto* parents=reinterpret_cast<const int16_t*>(base+0x9E4D0);
        const auto* mapped=static_cast<const int32_t*>(mapping);
        auto boneAt=[&](int index)->BonePose* {
            if (index<0 || index>=count || mapped[index]<0 || mapped[index]>=count) return nullptr;
            return static_cast<BonePose*>(transforms)+mapped[index];
        };
        pose.wrist=boneAt(wrist);
        if (!pose.wrist || !unitScale(*pose.wrist)) return false;
        pose.beforeWrist=pose.wrist->rotation;
        if (!pose.beforeWrist.normalize()) return false;
        Vec3 endpoint=pose.wrist->translation;
        int current=wrist;
        for (int i=0;i<12;++i) {
            const int parent=parents[current];
            if (parent<0 || parent>=current || parent==shoulder) return false;
            BonePose* bone=boneAt(parent);
            if (!bone || !unitScale(*bone)) return false;
            Quat q=bone->rotation;
            if (!q.normalize()) return false;
            if (names[parent]==boneHash("RightForeArm") || names[parent]==boneHash("RightForearm") ||
                names[parent]==boneHash("RightLowerArm") || names[parent]==boneHash("RightForeArm1")) {
                // Confirm the named bone actually belongs to the original shoulder chain.
                int ancestor=parent;
                while (ancestor!=shoulder) {
                    const int next=parents[ancestor];
                    if (next<0 || next>=ancestor) return false;
                    ancestor=next;
                }
                const float length=std::sqrt(endpoint.dot(endpoint));
                if (!std::isfinite(length) || length<0.05f || length>0.6f || !pose.parentPath.normalize()) return false;
                pose.axis=endpoint*(1/length);
                pose.forearm=bone;
                pose.beforeForearm=q;
                return true;
            }
            endpoint=bone->translation+q.rotate(endpoint);
            pose.parentPath=q*pose.parentPath;
            current=parent;
        }
        return false;
    }
    bool matchesCall(size_t at,size_t target) const {
        if (base[at]!=0xE8) return false;
        int32_t rel=0; std::memcpy(&rel,base+at+1,4);
        return base+at+5+rel==base+target;
    }
    bool patchCall(size_t at,unsigned char* destination) const {
        intptr_t distance=destination-(base+at+5);
        if(distance<std::numeric_limits<int32_t>::min() || distance>std::numeric_limits<int32_t>::max())return false;
        DWORD old=0; if(!VirtualProtect(base+at,5,PAGE_EXECUTE_READWRITE,&old))return false;
        int32_t relative=static_cast<int32_t>(distance); std::memcpy(base+at+1,&relative,4);
        FlushInstructionCache(GetCurrentProcess(),base+at,5);
        DWORD ignored=0; VirtualProtect(base+at,5,old,&ignored);return true;
    }
    void restoreCall(size_t at,size_t target,unsigned char* expected) const {
        int32_t relative=0;std::memcpy(&relative,base+at+1,4);
        if(base[at]==0xE8 && base+at+5+relative==expected)patchCall(at,base+target);
    }
    static void writeJump(unsigned char* where,void* target) {
        // jmp qword ptr [rip+0], followed by the absolute address.
        const unsigned char op[]={0xff,0x25,0,0,0,0};std::memcpy(where,op,6);std::memcpy(where+6,&target,sizeof target);
    }
    static unsigned char* allocateNear(unsigned char* module) {
        SYSTEM_INFO info{};GetSystemInfo(&info);
        const uintptr_t gran=info.dwAllocationGranularity;
        const uintptr_t origin=reinterpret_cast<uintptr_t>(module)&~(gran-1);
        for(uintptr_t distance=gran;distance<0x70000000;distance+=gran) {
            for(int sign : {1,-1}) {
                const uintptr_t address=sign>0?origin+distance:origin-distance;
                if(address<reinterpret_cast<uintptr_t>(info.lpMinimumApplicationAddress) || address>reinterpret_cast<uintptr_t>(info.lpMaximumApplicationAddress))continue;
                MEMORY_BASIC_INFORMATION mbi{};
                if(!VirtualQuery(reinterpret_cast<void*>(address),&mbi,sizeof mbi)||mbi.State!=MEM_FREE)continue;
                if(auto* memory=VirtualAlloc(reinterpret_cast<void*>(address),4096,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE))return static_cast<unsigned char*>(memory);
            }
        }
        return nullptr;
    }
};
