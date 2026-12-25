// Included in BrowserArmTurn. Guarded by the existing SHA-256 check on
// PhysicalPhoneDisplay 1.5.9. Dispatch is after AnimPoseApply has produced
// the animation buffer, before the mod would adjust the RIGHT arm.
public:
    bool pistolAvailable() const { return dualInstalled; }
    int pistolStatus() const { return poseStatus.load(std::memory_order_acquire); }
    void setPistolTurn(float amount) { pistolTurn.store(amount,std::memory_order_relaxed); }
    void setLeftGrip(float right,float depth,float up,float tilt,float yaw,float roll) {
        const float v[]={right,depth,up,tilt,yaw,roll};
        for(int i=0;i<6;++i) if(!std::isfinite(v[i]) || std::abs(v[i])>(i<3?140.f:90.f)) return;
        for(int i=0;i<6;++i) gripSettings[i].store(v[i],std::memory_order_relaxed);
    }
    static bool pistolMarker(float weight,float strength,float delay) {
        return weight==0.3125f && strength==0.6875f && (delay==4.375f || delay==4.5f);
    }
private:
    static constexpr size_t PoseCall=0x61D1, PoseTarget=0x6D20;
    using PoseFn=void(*)(void*,void*,uint32_t,const float*,uint8_t);
    PoseFn originalPose=nullptr;
    bool dualInstalled=false;
    std::atomic<int> poseStatus{0};
    std::atomic<float> pistolTurn{0};
    std::atomic<float> gripSettings[6]{};
    static void poseDispatch(void* owner,void* output,uint32_t lod,const float* params,uint8_t raised) {
        auto* self=instance;
        if (!params || !pistolMarker(params[6],params[7],params[8])) {
            self->originalPose(owner,output,lod,params,raised);
            return;
        }
        // Never run the right-arm modifier on the custom pistol, even when
        // the current partial pose has no left chain. Never retain the buffer.
        if (!owner || !output) return;
        int status=self->applyPistol(owner,output,lod,params);
        self->poseStatus.store(status,std::memory_order_release);
    }
    template<class T> static T field(const void* ptr,size_t at) {
        T v{}; std::memcpy(&v,static_cast<const unsigned char*>(ptr)+at,sizeof v); return v;
    }
    static float length(Vec3 v){return std::sqrt(v.dot(v));}
    static Quat angle(Vec3 axis,float deg) {
        const float a=deg*(3.14159265359f/360.0f);
        const Vec3 v=axis*std::sin(a);
        return {v.x,v.y,v.z,std::cos(a)};
    }
    static bool alignLink(Quat reference,Vec3 link,Vec3 direction,Quat& result) {
        const float a=length(link), b=length(direction);
        if (!(a>0.01f && b>0.01f) || !reference.normalize()) return false;
        const Vec3 from=reference.rotate(link*(1/a)), to=direction*(1/b);
        const float dot=std::clamp(from.dot(to),-1.0f,1.0f);
        if (!(dot>-0.9999f)) return false;
        const float s=std::sqrt(2.0f*(1.0f+dot));
        const Vec3 xyz=from.cross(to)*(1/s);
        result=Quat{xyz.x,xyz.y,xyz.z,s*0.5f}*reference;
        return result.normalize();
    }
    // The v2.50 FPP player_man and player_woman rigs have the same hierarchy.
    // Names and parent links must also match at runtime. Fingers are the
    // supplied phone hold, transferred across the palm's mirrored bind axes.
    struct FingerPose { int id,parent; const char* name; Quat q; };
    static const FingerPose* grip() {
        static constexpr FingerPose data[]={
            {33,23,"LeftInHandThumb",{.9317f,-.3127f,-.1608f,.0914f}},
            {34,23,"LeftInHandIndex",{.7534f,-.0497f,-.0276f,.6551f}},
            {35,23,"LeftInHandMiddle",{.6883f,.0146f,.0470f,.7238f}},
            {36,23,"LeftInHandRing",{.6531f,.0768f,.0889f,.7481f}},
            {37,23,"LeftInHandPinky",{.6603f,.1304f,.1985f,.7124f}},
            {45,33,"LeftHandThumb1",{-.0196f,.0041f,-.3277f,.9446f}},
            {46,34,"LeftHandIndex1",{.1019f,.1009f,-.1800f,.9732f}},
            {47,35,"LeftHandMiddle1",{.0754f,.0785f,-.2290f,.9673f}},
            {48,36,"LeftHandRing1",{.0433f,.0898f,-.2050f,.9737f}},
            {49,37,"LeftHandPinky1",{.0143f,.0310f,-.1929f,.9806f}},
            {55,45,"LeftHandThumb2",{.0822f,-.0001f,-.5033f,.8602f}},
            {56,46,"LeftHandIndex2",{0,0,-.2131f,.9770f}},
            {57,47,"LeftHandMiddle2",{0,0,-.1710f,.9853f}},
            {58,48,"LeftHandRing2",{0,0,-.1630f,.9866f}},
            {59,49,"LeftHandPinky2",{0,0,-.3022f,.9533f}},
            {65,56,"LeftHandIndex3",{0,0,-.2161f,.9764f}},
            {66,57,"LeftHandMiddle3",{-.0134f,-.0100f,-.3226f,.9464f}},
            {67,58,"LeftHandRing3",{-.0161f,.0326f,-.2882f,.9569f}},
            {68,59,"LeftHandPinky3",{.0771f,.0811f,-.3234f,.9396f}}
        };
        return data;
    }
    int applyPistol(const void* owner,const void* output,uint32_t lod,const float* p) const {
        constexpr int N=152;
        const auto* rig=field<const void*>(owner,0x40);
        const auto* buffer=field<const void*>(output,0x38);
        if (!rig || !buffer || field<int>(rig,0x58)!=N) return -1;
        const auto* names=field<const uint64_t*>(rig,0x50);
        const auto* parents=field<const int16_t*>(rig,0x40);
        auto* bones=field<BonePose*>(buffer,0);
        int count=field<int>(buffer,8);
        if (!bones || !names || !parents || count<N || count>4096 ||
            names[13]!=boneHash("Spine3") || names[14]!=boneHash("LeftShoulder") ||
            names[17]!=boneHash("LeftArm") || names[20]!=boneHash("LeftForeArm") ||
            names[23]!=boneHash("LeftHand") || names[24]!=boneHash("RightHand") ||
            names[118]!=boneHash("Torso_fppCamera_Aim_JNT") ||
            parents[14]!=13 || parents[17]!=14 || parents[20]!=17 || parents[23]!=20) return -2;

        // Same compact map as 1.5.9 (0x25F8..0x27B2). A present but
        // incomplete map is not an identity map. Reject aliasing writes.
        int idx[N];
        const auto* map=field<const void*>(output,0x30);
        const auto* pairs=map?field<const uint32_t*>(map,0x40):nullptr;
        const auto* ends=map?field<const uint16_t*>(map,0x50):nullptr;
        if (pairs && ends && lod>=16) return -3;
        const int end=pairs && ends ? ends[lod] : 0;
        if (end>4096) return -3;
        if (end) {
            std::fill_n(idx,N,-1);
            bool used[4096]{};
            for(int j=0;j<end;++j) {
                const auto id=pairs[2*j], slot=pairs[2*j+1];
                if (id>=N || slot>=static_cast<unsigned>(count) || idx[id]!=-1) continue;
                if (used[slot]) return -3;
                used[slot]=true;
                idx[id]=static_cast<int>(slot);
            }
        } else for(int i=0;i<N;++i) idx[i]=i;
        struct Global { Vec3 t; Quat q; };
        // Both chains end at the same root. Its world transform cancels
        // in camera space and may be absent on a compact weapon pose.
        auto relativeToRoot=[&](int i,Global& acc) {
            for(int depth=0;depth<24;++depth) {
                if(i==0) return acc.q.normalize();
                if(i<0 || i>=N || idx[i]<0 || parents[i]<0 || parents[i]>=i) return false;
                const auto& local=bones[idx[i]];
                auto rot=local.rotation;
                if(!rot.normalize() || !unitScale(local) || !(length(local.translation)<3.f)) return false;
                acc.t=local.translation+rot.rotate(acc.t);
                acc.q=rot*acc.q;
                i=parents[i];
            }
            return false;
        };
        Global cam{},chest{};
        if(!relativeToRoot(13,chest)) return -41;
        int reference=1;
        if(!relativeToRoot(118,cam) || !(length(cam.t+chest.t*-1)<.64f)) {
            // Some gun poses omit camera control joints. Reconstruct the eye
            // from the animated head using the stock first-person eye offset.
            Global head{};
            if (names[22]==boneHash("Head") && relativeToRoot(22,head) &&
                length(head.t+chest.t*-1)<.56f) {
                cam.t=head.t+head.q.rotate({-.038f,-.041f,0});
                cam.q=head.q*Quat{.70710678f,0,.70710678f,0};
                reference=3;
            } else {
                // Only the torso and left arm are required for the bind offset.
                cam.t=chest.t+chest.q.rotate({.268f,-.075f,0});
                cam.q=chest.q*Quat{.707020f,.0100f,.707020f,-.0100f};
                reference=5;
            }
            if(!cam.q.normalize()) return -42;
        }
        for(int i : {14,17,20,23})
            if(idx[i]<0 || !unitScale(bones[idx[i]])) return -5;
        for (int i=0;i<6;++i) if(!std::isfinite(p[i])) return -6;
        const float t=pistolTurn.load(std::memory_order_relaxed);
        const Vec3 x{1,0,0}, y{0,1,0}, z{0,0,1};
        // Phone-local X points into the screen, Y left, Z up. Positive
        // screen rotation turns the top toward the player's right.
        const Vec3 screen={-.163f+p[0]-.018f*t,.382f+p[1]+.018f*t,-.069f+p[2]+.012f*t};
        const Quat face=angle(z,104+p[4])*angle(y,8+p[3])*angle(x,90*t+p[5]);
        const Vec3 mount{.11618936f,-.03254648f,-.04257225f};
        const Quat gripQ{.69292572f,-.00549436f,.43867602f,.57217752f};
        // Rotate the wrist about its own center. The case is mounted with
        // the inverse transform by CET. Solve this before the elbow reach clamp.
        float h[6];
        for(int i=0;i<6;++i) h[i]=gripSettings[i].load(std::memory_order_relaxed);
        const Quat trim=angle(z,h[4])*angle(y,h[3])*angle(x,h[5]);
        const Quat hand=face*trim*gripQ.inverse();
        const Vec3 delta{h[1]*.001f,-h[0]*.001f,h[2]*.001f};
        const Vec3 desired=screen+face.rotate(delta+gripQ.inverse().rotate(mount)*-1);
        const auto& shoulder=bones[idx[14]];
        const Vec3 root=cam.q.inverse().rotate(chest.t+chest.q.rotate(shoulder.translation)+cam.t*-1);
        const Vec3 clavicle=bones[idx[17]].translation;
        const Vec3 humerus=bones[idx[20]].translation, radius=bones[idx[23]].translation;
        const float a=length(humerus), b=length(radius);
        if (!(a>.19f && a<.39f && b>.18f && b<.37f && length(clavicle)>.09f &&
              length(clavicle)<.27f && length(root)<.85f)) return -6;
        Quat clavQ,upperQ,lowerQ;
        if(!alignLink({-.0050f,.2217f,.9718f,.0801f},clavicle,Vec3{-.189f,.036f,-.136f}+root*-1,clavQ)) return -6;
        // Two-link IK in camera space. Preserve bone lengths and project an
        // out-of-reach slider target onto the reachable sphere.
        const Vec3 origin=root+clavQ.rotate(clavicle);
        const Vec3 line=desired+origin*-1;
        const float d=length(line);
        if(!(d>.025f && d<1.4f)) return -6;
        const Vec3 direction=line*(1/d);
        const float reach=std::clamp(d,std::abs(a-b)+.006f,a+b-.003f);
        const Vec3 pole={-.30f,-.06f,-1};
        const Vec3 out=pole+direction*(-pole.dot(direction));
        const float ol=length(out);
        if(!(ol>.001f)) return -6;
        const float u=(a*a-b*b+reach*reach)/(2*reach);
        const Vec3 elbow=direction*u+out*(std::sqrt((std::max)(0.0f,a*a-u*u))/ol);
        const Vec3 fore=direction*reach+elbow*-1;
        if(!alignLink({-.4667f,-.0791f,.6737f,.5676f},humerus,elbow,upperQ) ||
           !alignLink({-.0109f,-.4715f,.4676f,.7476f},radius,fore,lowerQ)) return -6;
        // Move pronation into the forearm about its own longitudinal axis.
        // This leaves both the wrist center and phone-facing direction fixed.
        Quat wrist=lowerQ.inverse()*hand;
        const Vec3 axis=radius*(1/b);
        if(wrist.w<0) wrist={-wrist.x,-wrist.y,-wrist.z,-wrist.w};
        const float twist=std::clamp(2*std::atan2(wrist.xyz().dot(axis),wrist.w)*57.29578f,-88.f,88.f);
        lowerQ=lowerQ*angle(axis,twist*.80f);
        Quat q[4]={chest.q.inverse()*cam.q*clavQ,clavQ.inverse()*upperQ,upperQ.inverse()*lowerQ,lowerQ.inverse()*hand};
        for(auto& v:q) if(!v.normalize()) return -6;
        auto* fingers=grip();
        for(int i=0;i<19;++i) {
            const auto& f=fingers[i];
            if(names[f.id]!=boneHash(f.name) || parents[f.id]!=f.parent) return -7;
        }
        // Commit only after every required transform has passed validation.
        constexpr int left[4]={14,17,20,23};
        for(int i=0;i<4;++i) bones[idx[left[i]]].rotation=q[i];
        for(int i=0;i<19;++i) {
            const auto& f=fingers[i];
            Quat local=f.q;
            if(idx[f.id]>=0 && local.normalize()) bones[idx[f.id]].rotation=local;
        }
        return reference + (d>reach+.002f ? 1 : 0);
    }
