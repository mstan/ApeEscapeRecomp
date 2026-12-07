// Explicit source vertices -> independent camera/object poses -> sampled view
// vertices. This qualification adapter uses a retained pair of submissions;
// cadence and effective widescreen/FOV projection are separate pending gates.
// The sampled vertex table. A shared handle, so the PSX_X_INTERP_FAST path can hand out the
// pair's persistent table without copying it; the original path owns a fresh table per call.
struct SampleMap {
    using Map=std::unordered_map<uint64_t,PsxPresentationSample>;
    std::shared_ptr<Map> map=std::make_shared<Map>();
    Map::const_iterator find(uint64_t key) const {return map->find(key);}
    Map::const_iterator end() const {return map->end();}
    Map::const_iterator begin() const {return map->begin();}
    size_t count(uint64_t key) const {return map->count(key);}
    size_t size() const {return map->size();}
    bool empty() const {return map->empty();}
    const PsxPresentationSample& at(uint64_t key) const {return map->at(key);}
    std::pair<Map::iterator,bool> emplace(uint64_t key,const PsxPresentationSample& value) {return map->emplace(key,value);}
};
struct GeometrySamples {
    SampleMap vertices;
    PsxPresentationCamera camera{};
    uint32_t paired=0;
    uint32_t derived=0;
    double alpha=1;
    const char* error="unknown geometry failure";
    int16_t camera_linear[9]{};
    int16_t old_camera_linear[9]{};
    int16_t lens_linear[9]{};
};
std::unique_ptr<Frame> copy_gpu_frame(const Frame& source) {
    auto copy=std::make_unique<Frame>();*copy=source;copy->texture_version=0;
    if(!source.texture_version || !psx_presentation_gpu_retain(source.texture_version))return nullptr;
    copy->texture_version=source.texture_version;return copy;
}
bool matrix_pose(const uint32_t words[8],bool rigid,PsxPresentationPose& pose) {
    double linear[9],translation[3];
    for(unsigned i=0;i<9;++i)linear[i]=double(int16_t(words[i/2]>>((i&1)*16)))/4096.0;
    for(unsigned i=0;i<3;++i)translation[i]=int32_t(words[5+i]);
    return psx_presentation_pose_from_matrix(&pose,linear,translation,rigid)!=0;
}
bool camera_lens(const Batch& ref,double scale[3]) {
    for(unsigned i=0;i<9;++i) {
        const int16_t value=int16_t(ref.lens[i/2]>>((i&1)*16));
        if(i%4==0) {if(value<=0)return false;scale[i/4]=value/4096.0;}
        else if(value)return false;
    }
    return scale[2]==1 && !ref.lens[5] && !ref.lens[6] && !ref.lens[7];
}
// PSX_X_INTERP_BONE_POSE (OFF by default; live key PSX_X_INTERP_BONE_POSE=0|1). A skeletal vertex is sampled as a
// point of its object root (world_root): its root-local position is blended LINEARLY between the two updates. A bone
// that turns fast between two 30 Hz updates (Spike's arm and the Stun Club in a swing, the net, the punch glove)
// then moves along the chord instead of the arc: the club shrinks toward the hand and the hand cuts the corner in
// the in-between image (a 90 degree step loses 29% of the radius, 180 degrees collapses to the pivot). With the
// switch ON, a skeletal vertex is a point of its own BONE: the object pose is the bone's world transform (the
// projected GTE matrix of that batch taken back through the explicit camera, exactly like the vertex itself), so
// the sampler slerps the bone and the vertex keeps its length. The vertex's bone-local position is recomputed
// from its exact world position, so both endpoints (alpha 0 and 1) stay the original native positions. A bone
// matrix that is not rotation x scale (shear) keeps the root pose. The topology id differs between the two modes,
// so a root-mode vertex is never blended with a bone-mode one (it takes the newer position, as an unpaired vertex).
std::atomic<bool> interp_bone_pose{false};
std::atomic<uint64_t> bone_pose_used{0},bone_pose_fail{0};
// World position of a local input point of batch b under the frame camera (the same path as source_object).
bool batch_world_point(const Batch& b,const PsxPresentationCamera& camera,const double inverse_view[9],const double lens[3],
    const double input[3],double world[3]) {
    double view[3],calibrated[3]={};
    for(unsigned row=0;row<3;++row) {
        view[row]=int32_t(b.matrix[5+row]);
        for(unsigned col=0;col<3;++col) {
            const unsigned index=row*3+col;
            view[row]+=double(int16_t(b.matrix[index/2]>>((index&1)*16)))*input[col]/4096.0;
        }
        view[row]/=lens[row];
    }
    for(unsigned row=0;row<3;++row)for(unsigned col=0;col<3;++col)calibrated[row]+=inverse_view[row*3+col]*view[col];
    return psx_presentation_pose_point(&camera.pose,calibrated,0,world)!=0;
}
bool bone_world_pose(const Batch& b,const PsxPresentationCamera& camera,const double inverse_view[9],const double lens[3],
    PsxPresentationPose& pose) {
    const double zero[3]={0,0,0};double origin[3],linear[9];
    if(!batch_world_point(b,camera,inverse_view,lens,zero,origin))return false;
    for(unsigned col=0;col<3;++col) {
        double unit[3]={0,0,0},point[3];unit[col]=4096;
        if(!batch_world_point(b,camera,inverse_view,lens,unit,point))return false;
        for(unsigned row=0;row<3;++row)linear[row*3+col]=(point[row]-origin[row])/4096.0;
    }
    pose={};
    if(psx_presentation_pose_from_matrix(&pose,linear,origin,0))return true;
    // Sheared (squash/stretch or fixed-point drift beyond the strict check): use the nearest orthogonal frame
    // (Gram-Schmidt from the first column) with the column lengths. Exact endpoints do not depend on it: the
    // vertex's local position is recomputed from its exact world position under this pose.
    double c[3][3],len[3];
    for(unsigned col=0;col<3;++col) {for(unsigned row=0;row<3;++row)c[col][row]=linear[row*3+col];len[col]=std::sqrt(c[col][0]*c[col][0]+c[col][1]*c[col][1]+c[col][2]*c[col][2]);}
    if(!(len[0]>1e-6) || !(len[1]>1e-6) || !(len[2]>1e-6))return false;
    const double det=c[0][0]*(c[1][1]*c[2][2]-c[1][2]*c[2][1])-c[1][0]*(c[0][1]*c[2][2]-c[0][2]*c[2][1])+c[2][0]*(c[0][1]*c[1][2]-c[0][2]*c[1][1]);
    double e0[3],e1[3],e2[3];
    for(unsigned k=0;k<3;++k)e0[k]=c[0][k]/len[0];
    const double d01=e0[0]*c[1][0]+e0[1]*c[1][1]+e0[2]*c[1][2];
    for(unsigned k=0;k<3;++k)e1[k]=c[1][k]-d01*e0[k];
    const double l1=std::sqrt(e1[0]*e1[0]+e1[1]*e1[1]+e1[2]*e1[2]);if(!(l1>1e-9))return false;
    for(unsigned k=0;k<3;++k)e1[k]/=l1;
    e2[0]=e0[1]*e1[2]-e0[2]*e1[1];e2[1]=e0[2]*e1[0]-e0[0]*e1[2];e2[2]=e0[0]*e1[1]-e0[1]*e1[0];
    const double sign=det<0?-1:1; // keep a mirrored bone mirrored (pose_from_matrix folds it into scale x)
    double fixed[9];
    for(unsigned row=0;row<3;++row) {fixed[row*3]=e0[row]*len[0];fixed[row*3+1]=e1[row]*len[1];fixed[row*3+2]=sign*e2[row]*len[2];}
    pose={};
    return psx_presentation_pose_from_matrix(&pose,fixed,origin,0)!=0;
}
// diag (PSX_RUNTIME_PERF_DIAG=1): why a frame has no original world-camera binding.
// At most one line per second: [camref-miss] t=..s side=old|new serial phase batches kinds=Sk/Rg/Wd/Tw/Te/Sd
// dom0/1/2 (root_domain over skeletal+rigid), dom1_life (dom1 with a lifetime), dom1_req (dom1+lifetime and
// required by a packet), src_packets (packets carrying a source token). Log only.
void camera_ref_miss_diag(const Frame& f,const char* side) {
    static int enabled=-1;
    if(enabled<0) {const char* e=std::getenv("PSX_RUNTIME_PERF_DIAG");enabled=e && e[0]=='1';}
    if(!enabled)return;
    static uint64_t last_ms=0,suppressed=0;const uint64_t now=SDL_GetTicks();
    if(last_ms && now-last_ms<1000) {++suppressed;return;}
    unsigned kinds[6]={},dom[3]={},dom1_life=0,dom1_req=0,src_packets=0;
    std::unordered_set<uint64_t> tokens;
    for(const auto& packet:f.packets) {
        bool any=false;
        for(uint64_t token:packet.source)if(token) {tokens.insert(token&~uint64_t(3));any=true;}
        src_packets+=any;
    }
    for(const auto& b:f.batches) {
        if(b.kind<6)++kinds[b.kind];
        if(b.kind==Skeletal || b.kind==Rigid) {
            if(b.root_domain<3)++dom[b.root_domain];
            if(b.root_domain==1 && b.lifetime) {++dom1_life;if(tokens.count(b.source))++dom1_req;}
        }
    }
    // Which batch kinds the packet tokens (and subdivision parents) resolve to.
    std::unordered_map<uint64_t,const Batch*> by_source;
    for(const auto& b:f.batches)by_source.emplace(b.source,&b);
    unsigned tok_kinds[6]={},tok_none=0,par_kinds[6]={},par_none=0;
    for(uint64_t id:tokens) {
        const auto found=by_source.find(id);
        if(found==by_source.end()) {++tok_none;continue;}
        if(found->second->kind<6)++tok_kinds[found->second->kind];
        if(found->second->kind==Subdivision)
            for(uint64_t parent:found->second->parents)if(parent) {
                const auto p=by_source.find(parent&~uint64_t(3));
                if(p==by_source.end())++par_none;else if(p->second->kind<6)++par_kinds[p->second->kind];
            }
    }
    std::fprintf(stderr,"[camref-miss] t=%.3fs side=%s serial=%llu phase=%u batches=%zu kinds=%u/%u/%u/%u/%u/%u "
        "dom0/1/2=%u/%u/%u dom1_life=%u dom1_req=%u packets=%zu src_packets=%u skeletons=%u "
        "tokens->kinds=%u/%u/%u/%u/%u/%u none=%u subdiv_parents->kinds=%u/%u/%u/%u/%u/%u none=%u suppressed=%llu\n",
        now/1000.0,side,(unsigned long long)f.serial,f.phase,f.batches.size(),kinds[0],kinds[1],kinds[2],kinds[3],
        kinds[4],kinds[5],dom[0],dom[1],dom[2],dom1_life,dom1_req,f.packets.size(),src_packets,f.skeletons,
        tok_kinds[0],tok_kinds[1],tok_kinds[2],tok_kinds[3],tok_kinds[4],tok_kinds[5],tok_none,
        par_kinds[0],par_kinds[1],par_kinds[2],par_kinds[3],par_kinds[4],par_kinds[5],par_none,
        (unsigned long long)suppressed);
    std::fflush(stderr);last_ms=now;suppressed=0;
}
const Batch* camera_reference(const Frame& frame) {
    // A DrawOTag may submit an earlier buffer while newer projections are
    // already observed. Follow actual packet lineage and derived parents;
    // unrelated projections do not select this submission's camera domain.
    std::unordered_map<uint64_t,const Batch*> sources;
    for(const auto& batch:frame.batches)sources.emplace(batch.source,&batch);
    std::unordered_set<uint64_t> required;
    std::vector<uint64_t> pending;
    for(const auto& packet:frame.packets)for(uint64_t token:packet.source)
        if(token)pending.push_back(token&~uint64_t(3));
    while(!pending.empty()) {
        const uint64_t id=pending.back();pending.pop_back();
        if(!required.insert(id).second)continue;
        const auto found=sources.find(id);
        if(found!=sources.end() && found->second->kind==Subdivision)
            for(uint64_t token:found->second->parents)if(token)pending.push_back(token&~uint64_t(3));
    }
    for(const auto& batch:frame.batches)
        if(batch.root_domain==1 && batch.lifetime && required.count(batch.source))return &batch;
    return nullptr;
}
bool inverse_linear(const double m[9],double out[9]) {
    const double cof[9]={m[4]*m[8]-m[5]*m[7],m[2]*m[7]-m[1]*m[8],m[1]*m[5]-m[2]*m[4],
        m[5]*m[6]-m[3]*m[8],m[0]*m[8]-m[2]*m[6],m[2]*m[3]-m[0]*m[5],
        m[3]*m[7]-m[4]*m[6],m[1]*m[6]-m[0]*m[7],m[0]*m[4]-m[1]*m[3]};
    const double det=m[0]*cof[0]+m[1]*cof[3]+m[2]*cof[6];
    if(!std::isfinite(det) || det<=1e-12)return false;
    for(unsigned i=0;i<9;++i){out[i]=cof[i]/det;if(!std::isfinite(out[i]))return false;}
    return true;
}
// Camera qualification outcome counters (reported periodically to stderr).
// 0 authored ok, 1 authored residual -> generic, 2 authored other -> generic,
// 3 generic ok, 4 generic row-length fail, 5 generic pose fail, 6 lens/validity fail
std::atomic<uint64_t> camera_outcomes[7]{};
bool authored_camera(const Batch& ref,const double linear[9],const double translation[3],
    const double lens[3],PsxPresentationCamera& camera,bool& residual_fail) {
    // Preserve the exact native optical centre and linear projection.
    // Only orientation comes from the original authored look vector.
    residual_fail=false;
    double inverse[9];if(!inverse_linear(linear,inverse))return false;
    camera.pose=ref.authored_camera;
    for(unsigned row=0;row<3;++row) {
        double residual=translation[row];
        for(unsigned col=0;col<3;++col)residual+=linear[row*3+col]*ref.authored_camera.position[col];
        // Original rotate/translate and diagonal-lens composition each
        // truncate once. This is their derived error bound, not a pose fit.
        if(std::abs(residual)>1+1/lens[row]+1e-8) {residual_fail=true;return false;}
        camera.pose.position[row]=0;
        for(unsigned col=0;col<3;++col)camera.pose.position[row]-=inverse[row*3+col]*translation[col];
    }
    PsxPresentationPose basis=camera.pose;
    for(double& value:basis.position)value=0;
    for(unsigned col=0;col<3;++col) {
        double unit[3]={},axis[3];unit[col]=1;
        if(!psx_presentation_pose_point(&basis,unit,0,axis))return false;
        for(unsigned row=0;row<3;++row) {
            camera.view_linear[row*3+col]=0;
            for(unsigned k=0;k<3;++k)camera.view_linear[row*3+col]+=linear[row*3+k]*axis[k];
        }
    }
    camera.flags=PSX_PRESENTATION_CAMERA_VIEW_LINEAR;
    return true;
}
// PSX_X_INTERP_CAMERA_ORTHO (OFF by default; live key PSX_X_INTERP_CAMERA_ORTHO=0|1). Some in-level cameras
// (seen in the user's 120/240 Hz sessions: up to 43 of 150 ticks per 5 s) carry a native view matrix whose rows are
// each unit length but not quite orthogonal (row1.row2 = -0.0036 after the lens; the pose check allows 0.002), so
// psx_presentation_pose_from_matrix refuses it ("new/old camera is not a qualified rigid transform") and the whole
// tick is shown native: a 33 ms hold in the middle of smooth play. With the switch ON such a matrix L (with its
// translation t) is split like the authored path does: pose = the nearest rotation R (polar decomposition of the
// row-normalized L; refused when any element moves by more than CameraOrthoMaxDelta), camera position = -L^-1 t,
// view_linear = L R^T. The projection L (p - c) stays exactly the native one at both ends of the pair.
std::atomic<bool> interp_camera_ortho{false};
std::atomic<uint64_t> camera_ortho_used{0},camera_ortho_refused{0};
constexpr double CameraOrthoMaxDelta=.02;
bool camera_ortho(const double raw[9],const double raw_translation[3],PsxPresentationCamera& camera) {
    double r[9];
    for(unsigned row=0;row<3;++row) {
        const double length=std::hypot(std::hypot(raw[row*3],raw[row*3+1]),raw[row*3+2]);
        if(!std::isfinite(length) || length<1e-9)return false;
        for(unsigned col=0;col<3;++col)r[row*3+col]=raw[row*3+col]/length;
    }
    double q[9];std::memcpy(q,r,sizeof q);
    for(unsigned it=0;it<12;++it) {
        double inv[9];if(!inverse_linear(q,inv))return false;
        for(unsigned row=0;row<3;++row)for(unsigned col=0;col<3;++col)q[row*3+col]=.5*(q[row*3+col]+inv[col*3+row]);
    }
    for(unsigned i=0;i<9;++i)if(!std::isfinite(q[i]) || std::abs(q[i]-r[i])>CameraOrthoMaxDelta)return false;
    PsxPresentationPose world_to_view{};const double zero[3]={0,0,0};
    if(!psx_presentation_pose_from_matrix(&world_to_view,q,zero,1))return false;
    double inverse[9];if(!inverse_linear(raw,inverse))return false;
    camera={};
    camera.pose.rotation[0]=world_to_view.rotation[0];
    for(unsigned i=1;i<4;++i)camera.pose.rotation[i]=-world_to_view.rotation[i];
    for(unsigned i=0;i<3;++i) {
        camera.pose.scale[i]=1;camera.pose.position[i]=0;
        for(unsigned k=0;k<3;++k)camera.pose.position[i]-=inverse[i*3+k]*raw_translation[k];
    }
    for(unsigned row=0;row<3;++row)for(unsigned col=0;col<3;++col) {
        camera.view_linear[row*3+col]=0;
        for(unsigned k=0;k<3;++k)camera.view_linear[row*3+col]+=raw[row*3+k]*q[col*3+k];
    }
    camera.flags=PSX_PRESENTATION_CAMERA_VIEW_LINEAR;
    return true;
}
bool frame_camera(const Batch& ref,PsxPresentationCamera& camera,bool force_generic=false) {
    PsxPresentationPose world_to_view{};
    double lens[3],linear[9],translation[3];
    if(!camera_lens(ref,lens) || !(ref.presentation_valid&1)) {++camera_outcomes[6];return false;}
    for(unsigned i=0;i<9;++i)
        linear[i]=double(int16_t(ref.camera[i/2]>>((i&1)*16)))/4096.0/lens[i/3];
    for(unsigned i=0;i<3;++i)translation[i]=int32_t(ref.camera[5+i])/lens[i];
    bool authored=false;
    if(ref.authored_camera_valid && !force_generic) {
        bool residual_fail=false;
        authored=authored_camera(ref,linear,translation,lens,camera,residual_fail);
        if(authored)++camera_outcomes[0];
        else {
            // The authored look-at no longer describes this native matrix
            // (stale constructor, shake, or a camera built elsewhere). The
            // native matrix itself is still a valid rigid view: use it
            // directly rather than discarding the whole intermediate frame.
            ++camera_outcomes[residual_fail?1:2];
            camera={};
        }
    }
    if(!authored) {
        double raw[9],raw_translation[3];std::memcpy(raw,linear,sizeof raw);std::memcpy(raw_translation,translation,sizeof raw_translation);
        // View rows are independently normalized camera basis axes. Removing
        // their bounded Q12 length error must precede rigid TRS conversion;
        // treating that row error as object-style column scale creates shear.
        for(unsigned row=0;row<3;++row) {
            const double length=std::hypot(std::hypot(linear[row*3],linear[row*3+1]),linear[row*3+2]);
            // Rows are re-normalized right here; the strict 16-unit bound only
            // rejected cameras whose Q12 construction rounded a little further.
            if(!std::isfinite(length) || std::abs(length-1)>64.0/4096.0) {++camera_outcomes[4];return false;}
            for(unsigned col=0;col<3;++col)linear[row*3+col]/=length;
            translation[row]/=length;
        }
        if(!psx_presentation_pose_from_matrix(&world_to_view,linear,translation,1)) {
            if(!interp_camera_ortho.load(std::memory_order_relaxed)) {++camera_outcomes[5];return false;}
            if(!camera_ortho(raw,raw_translation,camera)) {++camera_ortho_refused;++camera_outcomes[5];return false;}
            ++camera_ortho_used;++camera_outcomes[3];
        } else {
            const double origin[3]={0,0,0};
            if(!psx_presentation_pose_point(&world_to_view,origin,1,camera.pose.position)) {++camera_outcomes[5];return false;}
            ++camera_outcomes[3];
            camera.pose.rotation[0]=world_to_view.rotation[0];
            for(unsigned i=1;i<4;++i)camera.pose.rotation[i]=-world_to_view.rotation[i];
            for(unsigned i=0;i<3;++i)camera.pose.scale[i]=1;
        }
    }
    camera.focal_x=ref.presentation[0].focal_x*lens[0];
    camera.focal_y=ref.presentation[0].focal_y*lens[1];
    camera.center_x=ref.presentation[0].center_x;
    camera.center_y=ref.presentation[0].center_y;
    camera.near_z=ref.presentation[0].near_z;
    return camera.focal_x>0;
}
using VertexKey=std::tuple<uint64_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t>;
struct VertexRef { const Batch* batch=nullptr;unsigned corner=0;bool ambiguous=false;bool drawn=false; };
using VertexMap=std::map<VertexKey,VertexRef>;
VertexKey vertex_key(const Batch& b,unsigned corner) {
    return {b.lifetime^(uint64_t(b.instance)<<48),b.descriptor&0x1FFFFFFFu,b.asset,b.bone,b.source_vertex[corner],b.kind};
}
// PSX_X_INTERP_DRAWN_KEY (OFF by default; live key PSX_X_INTERP_DRAWN_KEY=0|1). A vertex key (object lifetime,
// descriptor, asset, bone, vertex index) seen twice in one submission with different matrices was ambiguous, so
// none of its polygons got a sample: they were drawn at the newer frame's native position (30 Hz) inside the
// interpolated image. Measured (Fossil Field, Stun Club swing): Spike's skeleton is projected twice per
// submission with the same root and slightly different bone matrices, and only the SECOND projection's tokens
// are in the display list; the same holds for the monkeys (shared mailbox template) and the camera-domain World
// props: ~60% of Spike's textured triangles, most monkey triangles and many prop triangles stayed at 30 Hz.
// With the switch ON a conflict is resolved by lineage: the projection whose source token is referenced by the
// submitted packets (directly or as a subdivision parent: the same `required` set that selects the camera
// reference) wins over projections that nothing draws. Two drawn projections with different data stay
// ambiguous (e.g. one rigid prop model instanced at several places), as before.
std::atomic<bool> interp_drawn_key{false};
// PSX_X_INTERP_OWN_POSE (OFF by default; live key PSX_X_INTERP_OWN_POSE=0|1). Skeletal/rigid projections whose root
// matrix was not composed from the world camera at 0x8002FF50 (root_domain 0) were never sampled: their polygons
// stayed at the newer frame's native position (30 Hz) inside the interpolated image. Measured: the Stun Club
// (rigid 800EC060 handle, 800EC0F0 glowing blade) is drawn this way, its matrix built from Spike's hand, so in a
// swing the club stepped at 30 Hz while Spike's body (camera domain) moved at 60 Hz. With the switch ON such a
// projection (with a lifetime witness, same camera/lens/projection words as the frame's camera reference) is
// sampled as an object whose pose is its own projected GTE matrix taken back through the explicit camera (the
// object's exact world transform when it lives in the world camera's view; bone_world_pose). Polygons the UI
// prepass marks as presented UI never use samples, as before.
std::atomic<bool> interp_own_pose{false};
bool admitted_source(const Batch& b,bool own_pose) {
    if(b.kind==Subdivision)return false;
    if((b.kind==Skeletal || b.kind==Rigid) && b.root_domain!=1)return own_pose && b.root_domain==0 && b.lifetime;
    return true;
}
// Merge one more (batch, corner) with the same key into ref. same = matrix, world_root and input all equal.
void merge_vertex_ref(VertexRef& ref,const Batch& b,unsigned corner,bool same,bool drawn,bool drawn_key) {
    if(same) {if(drawn_key && drawn && !ref.drawn) {ref.batch=&b;ref.corner=corner;ref.drawn=true;}return;}
    if(!drawn_key || (ref.drawn && drawn)) {ref.ambiguous=true;return;}
    if(ref.drawn)return;
    if(drawn) {ref.batch=&b;ref.corner=corner;ref.ambiguous=false;ref.drawn=true;return;}
    ref.ambiguous=true;
}
bool same_vertex_data(const Batch& b,unsigned i,const Batch& other,unsigned c) {
    return !std::memcmp(b.matrix,other.matrix,sizeof b.matrix) && !std::memcmp(b.world_root,other.world_root,sizeof b.world_root) &&
        b.input[i*2]==other.input[c*2] && b.input[i*2+1]==other.input[c*2+1];
}
// Batch sources referenced by the submitted packets, following subdivision parents (camera_reference's set).
std::unordered_set<uint64_t> drawn_sources(const Frame& frame) {
    std::unordered_map<uint64_t,const Batch*> sources;
    for(const auto& batch:frame.batches)sources.emplace(batch.source,&batch);
    std::unordered_set<uint64_t> required;std::vector<uint64_t> pending;
    for(const auto& packet:frame.packets)for(uint64_t token:packet.source)if(token)pending.push_back(token&~uint64_t(3));
    while(!pending.empty()) {
        const uint64_t id=pending.back();pending.pop_back();
        if(!required.insert(id).second)continue;
        const auto found=sources.find(id);
        if(found!=sources.end() && found->second->kind==Subdivision)
            for(uint64_t token:found->second->parents)if(token)pending.push_back(token&~uint64_t(3));
    }
    return required;
}
// PSX_X_INTERP_INSTANCE_KEY (OFF by default; live key PSX_X_INTERP_INSTANCE_KEY=0|1). Some models are drawn
// several times per frame from one object record: same lifetime, model, asset and bone, different matrices (the
// Monkey Radar's 4 rotating parts 800EC160: 4 drawn copies per key, 48 of 64 differing in matrix; the HUD gadget
// ring 800F4D20: 8 copies). Their vertex keys were ambiguous, so they stayed native (30 Hz) inside every
// interpolated image. With the switch, each distinct matrix among the DRAWN batches of one (lifetime, model, asset,
// bone, kind) gets an instance number in submission order (first copy 0), folded into the vertex key; copies that
// are not drawn keep 0, so DRAWN_KEY's drawn-copy choice is unchanged. Assigned once per frame at capture end.
// Pairs only when both frames have the copy; a reordered list would mismatch copies (not seen in measurements).
std::atomic<bool> interp_instance_key{false};
std::atomic<uint64_t> instance_batches{0},instance_frames{0};
// PSX_X_INTERP_INSTANCE_TRACK (OFF by default; live key PSX_X_INTERP_INSTANCE_TRACK=0|1; only acts with
// PSX_X_INTERP_INSTANCE_KEY ON). The gold triangle coins (energy chips) are such multi-copy records: one record
// (800F4D20, 800F4D30, ...) draws several coins per frame, each copy with its own matrix. Copies that are culled
// (leaving the view while the camera turns or Spike walks, or a collected coin) shift the submission-order numbers of
// every later copy, so copy k of the older frame was paired with a DIFFERENT coin of the newer frame: the in-between
// images drew coins sliding/flipping between two coin positions (measured in Crumbling Castle while turning: per 5 s
// 359 paired coin vertices moved > 256 units in one tick, 84 turned > 90 degrees; 0 when nothing is culled).
// With the switch, a copy keeps its number across frames: each copy's world transform (its GTE matrix taken back
// through its own camera words: origin and linear part) is compared with the previous frame's copies of the same
// record. Same copy count and every copy's origin within InstanceTrackMaxStep units of the same-numbered copy: the
// numbers stay as they were (rotation is not compared: fast bones and the radar parts keep pairing). Otherwise the
// copies are matched greedily by origin distance + 256 x rotation difference (origins within InstanceTrackMaxStep);
// a copy without a match gets a number no copy of the previous frame had (unpaired: it shows its newer position,
// like any new object). A record seen for the first time numbers its copies in submission order (INSTANCE_KEY alone).
std::atomic<bool> interp_instance_track{false};
std::atomic<uint64_t> instance_track_matched{0},instance_track_fresh{0},instance_track_renumbered{0};
constexpr double InstanceTrackMaxStep=512,InstanceTrackTurnWeight=256;
struct TrackCopy {double origin[3],linear[9];uint32_t id;};
struct TrackGroup {std::vector<TrackCopy> copies;uint64_t serial=0;};
using TrackKey=std::tuple<uint64_t,uint32_t,uint32_t,uint32_t,uint32_t>;
std::map<TrackKey,TrackGroup> instance_track_groups;uint64_t instance_track_epoch=0;
bool inverse_linear(const double m[9],double out[9]);
bool camera_lens(const Batch& ref,double scale[3]);
// World transform of a batch's model matrix: camera v = C p + c, model v = M x + m (both after the lens), so the
// copy's origin is C^-1 (m - c) and its linear part C^-1 M. Camera-independent for a copy that does not move.
bool copy_world_transform(const Batch& b,double origin[3],double linear[9]) {
    double lens[3];if(!camera_lens(b,lens))return false;
    double c[9],ci[9],m[9],d[3];
    for(unsigned i=0;i<9;++i) {
        c[i]=double(int16_t(b.camera[i/2]>>((i&1)*16)))/4096.0/lens[i/3];
        m[i]=double(int16_t(b.matrix[i/2]>>((i&1)*16)))/4096.0/lens[i/3];
    }
    for(unsigned i=0;i<3;++i)d[i]=(double(int32_t(b.matrix[5+i]))-double(int32_t(b.camera[5+i])))/lens[i];
    if(!inverse_linear(c,ci))return false;
    for(unsigned r=0;r<3;++r) {
        origin[r]=0;for(unsigned k=0;k<3;++k)origin[r]+=ci[r*3+k]*d[k];
        for(unsigned col=0;col<3;++col) {linear[r*3+col]=0;for(unsigned k=0;k<3;++k)linear[r*3+col]+=ci[r*3+k]*m[k*3+col];}
    }
    return true;
}
// Numbers this frame's copies of one record (cur, in submission order) from the previous frame's copies (prev).
// ok[i]=false: no world transform (never matched). Returns ids; updates the counters.
std::vector<uint32_t> track_copy_ids(const std::vector<TrackCopy>& prev,bool first_seen,std::vector<TrackCopy>& cur,const std::vector<bool>& ok) {
    std::vector<uint32_t> ids(cur.size(),UINT32_MAX);
    bool in_order=!first_seen && prev.size()==cur.size();
    for(size_t i=0;in_order && i<cur.size();++i) {
        double step=0;for(unsigned k=0;k<3;++k)step+=(cur[i].origin[k]-prev[i].origin[k])*(cur[i].origin[k]-prev[i].origin[k]);
        in_order=ok[i] && std::sqrt(step)<InstanceTrackMaxStep;
    }
    if(first_seen) {for(size_t i=0;i<cur.size();++i)ids[i]=uint32_t(i);}
    else if(in_order) {for(size_t i=0;i<cur.size();++i)ids[i]=prev[i].id;instance_track_matched+=cur.size();}
    else {
        struct Cand {double cost;uint32_t i,j;};std::vector<Cand> cand;
        for(uint32_t i=0;i<cur.size();++i)if(ok[i])for(uint32_t j=0;j<prev.size();++j) {
            double step=0,turn=0;
            for(unsigned k=0;k<3;++k)step+=(cur[i].origin[k]-prev[j].origin[k])*(cur[i].origin[k]-prev[j].origin[k]);
            for(unsigned k=0;k<9;++k)turn+=(cur[i].linear[k]-prev[j].linear[k])*(cur[i].linear[k]-prev[j].linear[k]);
            step=std::sqrt(step);turn=std::sqrt(turn);
            if(step<InstanceTrackMaxStep)cand.push_back({step+InstanceTrackTurnWeight*turn,i,j});
        }
        std::sort(cand.begin(),cand.end(),[](const Cand& a,const Cand& b){return a.cost<b.cost || (a.cost==b.cost && (a.i<b.i || (a.i==b.i && a.j<b.j)));});
        std::vector<bool> used(prev.size(),false);
        for(const Cand& c:cand)if(ids[c.i]==UINT32_MAX && !used[c.j]) {ids[c.i]=prev[c.j].id;used[c.j]=true;++instance_track_matched;}
        uint32_t next=0;
        const auto taken=[&](uint32_t id) {
            for(const auto& p:prev)if(p.id==id)return true;
            for(uint32_t x:ids)if(x==id)return true;
            return false;
        };
        for(size_t i=0;i<cur.size();++i)if(ids[i]==UINT32_MAX) {
            while(next<255 && taken(next))++next;
            ids[i]=next<255?next:255;if(next<255)++next;++instance_track_fresh;
        }
    }
    for(size_t i=0;i<cur.size();++i) {cur[i].id=ids[i];if(ids[i]!=i)++instance_track_renumbered;}
    return ids;
}
void assign_instances(Frame& f) {
    if(!interp_instance_key.load(std::memory_order_relaxed))return;
    const auto drawn=drawn_sources(f);
    std::map<TrackKey,std::vector<const uint32_t*>> seen;
    std::map<TrackKey,std::vector<Batch*>> members,all; // per group: first batch of each copy (submission order) / every batch
    uint64_t moved=0;
    for(auto& b:f.batches) {
        if(!(b.kind==Skeletal || b.kind==Rigid) || !b.lifetime || !drawn.count(b.source))continue;
        const TrackKey key=std::make_tuple(b.lifetime,b.descriptor&0x1FFFFFFFu,b.asset,b.bone,b.kind);
        auto& v=seen[key];
        unsigned i=0;for(;i<v.size();++i)if(!std::memcmp(v[i],b.matrix,sizeof b.matrix))break;
        if(i==v.size()) {if(v.size()>=255)continue;v.push_back(b.matrix);members[key].push_back(&b);}
        b.instance=i;if(i)++moved;all[key].push_back(&b);
    }
    if(interp_instance_track.load(std::memory_order_relaxed)) {
        if(f.epoch!=instance_track_epoch) {instance_track_groups.clear();instance_track_epoch=f.epoch;}
        for(auto& e:members) {
            std::vector<TrackCopy> cur(e.second.size());std::vector<bool> ok(cur.size());
            for(size_t i=0;i<cur.size();++i)ok[i]=copy_world_transform(*e.second[i],cur[i].origin,cur[i].linear);
            auto found=instance_track_groups.find(e.first);
            const bool first=found==instance_track_groups.end();
            static const std::vector<TrackCopy> none;
            const auto ids=track_copy_ids(first?none:found->second.copies,first,cur,ok);
            for(Batch* b:all[e.first])if(b->instance<ids.size())b->instance=ids[b->instance]; // copy index -> tracked id
            TrackGroup& g=instance_track_groups[e.first];g.copies=std::move(cur);g.serial=f.serial;
        }
        for(auto it=instance_track_groups.begin();it!=instance_track_groups.end();)
            if(f.serial>it->second.serial+8)it=instance_track_groups.erase(it);else ++it;
    }
    instance_batches+=moved;++instance_frames;
}
VertexMap vertex_map(const Frame& f,const Batch& ref) {
    VertexMap result;
    const bool drawn_key=interp_drawn_key.load(std::memory_order_relaxed),own_pose=interp_own_pose.load(std::memory_order_relaxed);
    std::unordered_set<uint64_t> drawn;if(drawn_key)drawn=drawn_sources(f);
    for(const auto& b:f.batches) {
        if(!admitted_source(b,own_pose) ||
            std::memcmp(b.lens,ref.lens,sizeof b.lens) ||
            std::memcmp(b.camera,ref.camera,sizeof b.camera) || std::memcmp(b.projection,ref.projection,sizeof b.projection))continue;
        const bool is_drawn=drawn_key && drawn.count(b.source);
        for(unsigned i=0;i<b.vertex_count;++i) {
            if(!(b.presentation_valid&(1u<<i)))continue;
            const auto key=vertex_key(b,i);const auto found=result.find(key);
            if(found==result.end())result.emplace(key,VertexRef{&b,i,false,is_drawn});
            else merge_vertex_ref(found->second,b,i,same_vertex_data(b,i,*found->second.batch,found->second.corner),is_drawn,drawn_key);
        }
    }
    return result;
}
bool source_object(const VertexRef& source,const PsxPresentationCamera& camera,const double inverse_view[9],
    uint64_t identity,PsxPresentationObject& object,PsxPresentationVertex vertices[3]) {
    if(source.ambiguous)return false;
    const Batch& b=*source.batch;const unsigned corner=source.corner;
    object={};object.identity=identity;object.lifetime=b.lifetime;
    object.topology=uint64_t(b.asset)<<32 | b.bone;
    object.pose.rotation[0]=1;for(unsigned i=0;i<3;++i)object.pose.scale[i]=1;
    const bool own=(b.kind==Skeletal || b.kind==Rigid) && !b.root_domain && b.lifetime && interp_own_pose.load(std::memory_order_relaxed);
    if(b.root_domain) {
        if(!matrix_pose(b.world_root,false,object.pose))return false;
    } else if(!own)object.flags|=PSX_PRESENTATION_NATIVE;
    if(!b.lifetime)object.flags|=PSX_PRESENTATION_NATIVE;
    const int16_t input[3]={int16_t(b.input[corner*2]),int16_t(b.input[corner*2]>>16),int16_t(b.input[corner*2+1])};
    double view[3],world[3],local[3],lens[3];
    if(!camera_lens(b,lens))return false;
    if(own && !bone_world_pose(b,camera,inverse_view,lens,object.pose))return false;
    for(unsigned row=0;row<3;++row) {
        view[row]=int32_t(b.matrix[5+row]);
        for(unsigned col=0;col<3;++col) {
            const unsigned index=row*3+col;
            view[row]+=double(int16_t(b.matrix[index/2]>>((index&1)*16)))*input[col]/4096.0;
        }
        view[row]/=lens[row];
    }
    // Use the explicit camera and original world root. Local-space residuals
    // retain the original bone animation and fixed-point matrix roundoff.
    double calibrated[3]={};
    for(unsigned row=0;row<3;++row)for(unsigned col=0;col<3;++col)
        calibrated[row]+=inverse_view[row*3+col]*view[col];
    if(!psx_presentation_pose_point(&camera.pose,calibrated,0,world))return false;
    if(b.kind==Skeletal && b.root_domain && b.lifetime && interp_bone_pose.load(std::memory_order_relaxed)) {
        PsxPresentationPose bone;
        if(bone_world_pose(b,camera,inverse_view,lens,bone)) {object.pose=bone;object.topology=~object.topology;}
    }
    if(!psx_presentation_pose_point(&object.pose,world,1,local))return false;
    for(unsigned i=0;i<3;++i) {
        vertices[i]={};for(unsigned k=0;k<3;++k)vertices[i].position[k]=local[k];vertices[i].rgba=0xFFFFFFFFu;
    }
    object.vertices=vertices;object.vertex_count=3;return true;
}
bool sample_derived(uint64_t token,const std::unordered_map<uint64_t,const Batch*>& sources,
    GeometrySamples& result,unsigned depth=0) {
    if(result.vertices.count(token))return true;
    if(depth>8 || (token&3))return false;
    const auto found=sources.find(token);
    if(found==sources.end() || found->second->kind!=Subdivision)return false;
    const Batch& edge=*found->second;
    for(uint64_t parent:edge.parents)if(!sample_derived(parent,sources,result,depth+1))return false;
    const auto a=result.vertices.at(edge.parents[0]),b=result.vertices.at(edge.parents[1]);
    if(a.view[2]<=0 || b.view[2]<=0)return false;
    if(edge.edge_style==3) {
        // PSX_X_INTERP_WATER_BIND: the original screen-space water wobble of this vertex (newer frame).
        PsxPresentationSample out=a;
        out.view[0]+=double(int32_t(edge.local[0]))*a.view[2]/result.camera.focal_x;
        out.view[1]+=double(int32_t(edge.local[1]))*a.view[2]/result.camera.focal_y;
        result.vertices.emplace(token,out);++result.derived;return true;
    }
    const double za=std::max(164.0,a.view[2]),zb=std::max(164.0,b.view[2]);
    PsxPresentationSample out{};out.view[2]=(za+zb)*.5;
    for(unsigned k=0;k<2;++k)out.view[k]=(a.view[k]*za/a.view[2]+b.view[k]*zb/b.view[2])*.5;
    const double ax=a.view[0]/a.view[2],bx=b.view[0]/b.view[2];
    const double ay=a.view[1]/a.view[2],by=b.view[1]/b.view[2];
    const int bias_x=edge.edge_style==1 ? ay<by : edge.edge_style==2 ? by<ay : 0;
    const int bias_y=edge.edge_style==1 ? bx<ax : edge.edge_style==2 ? ax<bx : 0;
    out.view[0]+=bias_x*out.view[2]/result.camera.focal_x;
    out.view[1]+=bias_y*out.view[2]/result.camera.focal_y;
    out.interpolated=a.interpolated && b.interpolated;
    result.vertices.emplace(token,out);++result.derived;return true;
}
// Test-build split of geometry_samples, printed as [interp-split] with [interp-time].
enum {S_CAMREF,S_CAMERA,S_VMAP,S_SCENE,S_SAMPLE,S_POST,S_COUNT};
StageTime interp_split[S_COUNT];
struct SplitClock {
    uint64_t t=interp_now_ns();
    void lap(unsigned stage) {const uint64_t now=interp_now_ns();interp_split[stage].add(now-t);t=now;}
};
// ---- cutscene camera cuts (helper cutscene, session 20261206-s4) ---------------------------------
// The guard below (1536 units / 45 degrees in one 30 Hz update) catches doorway and respawn cuts. Scripted
// cutscene cameras (level fly-in, catch sequences, boss intros) also cut between shots that are close
// together, which the fixed guard lets through: the interpolated frame would show a view from between the
// two shots. PSX_X_INTERP_SCENE_CUT (OFF by default; live key) adds a motion-continuity test: a pair whose
// camera step is far larger than the step of the previous adjacent pair (and larger than a small floor) is a
// cut. Applied in every phase (a real cut is a cut everywhere); in phase 3 play the camera follows Spike and
// steps stay continuous, so it only fires at true jumps. PSX_X_INTERP_CUT_DIAG=1 logs [interp-cam] per pair.
std::atomic<bool> interp_scene_cut_on{false};
bool interp_cut_diag=false;
struct CutHistory {uint64_t serial=0;double distance=0,turn=0;bool cut=false;} cut_history;
std::atomic<uint64_t> scene_cuts{0};
bool interp_scene_cut(const Frame& old_frame,const Frame& new_frame,const PsxPresentationCamera&,const PsxPresentationCamera&,
                      double distance,double turn) {
    const CutHistory prev=cut_history;
    if(prev.serial && prev.serial==new_frame.serial)return prev.cut; // same pair again (another alpha)
    bool cut=false;
    // Previous pair must be the adjacent one (its newer frame = our older frame) and not itself a cut;
    // otherwise there is no motion history and no verdict.
    const bool have=prev.serial && prev.serial==old_frame.serial && !prev.cut;
    if(interp_scene_cut_on.load(std::memory_order_relaxed) && have) {
        const double dist_limit=std::max(96.0,6.0*prev.distance+32.0);
        const double turn_limit=std::max(0.10,6.0*prev.turn+0.035);
        cut=distance>dist_limit || turn>turn_limit;
    }
    cut_history={new_frame.serial,distance,turn,cut};
    if(cut)++scene_cuts;
    if(interp_cut_diag)std::fprintf(stderr,"[interp-cam] t=%.3fs serial=%llu phase=%u/%u dist=%.1f turn=%.4f prev=%s%.1f/%.4f%s\n",
        SDL_GetTicks()/1000.0,(unsigned long long)new_frame.serial,old_frame.phase,new_frame.phase,distance,turn,
        have?"":"(none)",prev.distance,prev.turn,cut?" CUT":"");
    return cut;
}
bool geometry_samples_original(const Frame& old_frame,const Frame& new_frame,double alpha,GeometrySamples& result) {
    const auto fail=[&](const char* reason) {result.error=reason;return false;};
    SplitClock split;
    const Batch* a=camera_reference(old_frame),*b=camera_reference(new_frame);
    split.lap(S_CAMREF);
    if(!a || !b) {camera_ref_miss_diag(a ? new_frame : old_frame,a ? "new" : "old");
        return fail("missing original world-camera composition binding");}
    for(unsigned i=0;i<9;++i) {
        result.camera_linear[i]=int16_t(b->camera[i/2]>>((i&1)*16));
        result.old_camera_linear[i]=int16_t(a->camera[i/2]>>((i&1)*16));
        result.lens_linear[i]=int16_t(b->lens[i/2]>>((i&1)*16));
    }
    if(old_frame.serial>=new_frame.serial)return fail("source submissions not ordered");
    PsxPresentationCamera old_camera{},new_camera{};
    if(!frame_camera(*a,old_camera))return fail("old camera is not a qualified rigid transform");
    if(!frame_camera(*b,new_camera))return fail("new camera is not a qualified rigid transform");
    if(old_camera.flags!=new_camera.flags) {
        // One side used the authored look-at and the other the native matrix.
        // Blend like with like: both from their native matrices.
        old_camera={};new_camera={};
        if(!frame_camera(*a,old_camera,true))return fail("old camera is not a qualified rigid transform");
        if(!frame_camera(*b,new_camera,true))return fail("new camera is not a qualified rigid transform");
    }
    {
        // Camera cut guard: a jump this large in one 30 Hz update is a cut
        // (doorway, respawn, scripted camera), not motion to blend through.
        double distance=0,dot=0;
        for(unsigned i=0;i<3;++i) {const double d=new_camera.pose.position[i]-old_camera.pose.position[i];distance+=d*d;}
        double na=0,nb=0;
        for(unsigned i=0;i<4;++i) {
            dot+=old_camera.pose.rotation[i]*new_camera.pose.rotation[i];
            na+=old_camera.pose.rotation[i]*old_camera.pose.rotation[i];nb+=new_camera.pose.rotation[i]*new_camera.pose.rotation[i];
        }
        if(na>0 && nb>0)dot/=std::sqrt(na*nb);
        const double turn=2*std::acos(std::min(1.0,std::abs(dot)));
        if(interp_scene_cut(old_frame,new_frame,old_camera,new_camera,std::sqrt(distance),turn))return fail("scene camera cut");
        if(std::sqrt(distance)>1536 || turn>0.7854)return fail("camera cut");
    }
    double old_inverse[9]={1,0,0,0,1,0,0,0,1},new_inverse[9]={1,0,0,0,1,0,0,0,1};
    if((old_camera.flags && !inverse_linear(old_camera.view_linear,old_inverse)) ||
        (new_camera.flags && !inverse_linear(new_camera.view_linear,new_inverse)))return fail("singular camera view adjustment");
    split.lap(S_CAMERA);
    const auto old_vertices=vertex_map(old_frame,*a),new_vertices=vertex_map(new_frame,*b);
    split.lap(S_VMAP);
    if(new_vertices.empty() || new_vertices.size()>24576)return fail("no bounded vertices in camera domain");
    const uint32_t cap=uint32_t(new_vertices.size());
    using ScenePtr=std::unique_ptr<PsxPresentationScene,decltype(&psx_presentation_scene_destroy)>;
    ScenePtr old_scene(psx_presentation_scene_create(cap,cap*3,1,4),psx_presentation_scene_destroy);
    ScenePtr new_scene(psx_presentation_scene_create(cap,cap*3,1,4),psx_presentation_scene_destroy);
    if(!old_scene || !new_scene ||
        !psx_presentation_scene_begin(old_scene.get(),old_frame.epoch,old_frame.serial,&old_camera) ||
        !psx_presentation_scene_begin(new_scene.get(),new_frame.epoch,new_frame.serial,&new_camera))return fail("scene camera ingestion failed");
    const uint32_t dummy=0xFFFFFFFFu;uint32_t resource;
    if(!psx_presentation_scene_resource(old_scene.get(),&dummy,4,&resource) ||
        !psx_presentation_scene_resource(new_scene.get(),&dummy,4,&resource))return fail("scene resource ingestion failed");
    std::map<VertexKey,uint64_t> identities;uint64_t next=1;
    for(const auto& entry:new_vertices) {
        PsxPresentationObject object{};PsxPresentationVertex vertices[3];
        if(!source_object(entry.second,new_camera,new_inverse,next,object,vertices))continue;
        if(!psx_presentation_scene_append(new_scene.get(),&object))return fail("new source object ingestion failed");
        identities.emplace(entry.first,next++);
        const auto old=old_vertices.find(entry.first);
        if(old!=old_vertices.end() && !(object.flags&PSX_PRESENTATION_NATIVE) &&
            source_object(old->second,old_camera,old_inverse,object.identity,object,vertices))
            if(!psx_presentation_scene_append(old_scene.get(),&object))return fail("old source object ingestion failed");
    }
    if(identities.empty() || !psx_presentation_scene_seal(old_scene.get()) || !psx_presentation_scene_seal(new_scene.get()))return fail("no qualified sealed objects");
    std::vector<PsxPresentationSample> samples(identities.size()*3);
    split.lap(S_SCENE);
    if(!psx_presentation_scene_sample(old_scene.get(),new_scene.get(),alpha,&result.camera,samples.data(),uint32_t(samples.size())))return fail("geometry sample failed");
    split.lap(S_SAMPLE);
    std::unordered_map<uint64_t,PsxPresentationSample> sampled_ids;
    for(size_t i=0;i<samples.size();i+=3) {
        sampled_ids.emplace(samples[i].identity,samples[i]);if(samples[i].interpolated)++result.paired;
    }
    const bool own_pose=interp_own_pose.load(std::memory_order_relaxed);
    for(const auto& batch:new_frame.batches)if(admitted_source(batch,own_pose))
        for(unsigned i=0;i<batch.vertex_count;++i) {
            const auto id=identities.find(vertex_key(batch,i));
            // Only a source admitted into the exact current camera domain can
            // receive a sample, including duplicate native material passes.
            if(id!=identities.end() && !std::memcmp(batch.camera,b->camera,sizeof batch.camera) &&
                !std::memcmp(batch.lens,b->lens,sizeof batch.lens) &&
                !std::memcmp(batch.projection,b->projection,sizeof batch.projection) &&
                (batch.presentation_valid&(1u<<i))) {
                auto sample=sampled_ids.at(id->second);
                const auto& projection=batch.presentation[i];
                // Dome/depth-specific horizontal projection is an explicit
                // original GTE operand, separate from the shared camera pose.
                sample.view[0]*=projection.focal_x/b->presentation[0].focal_x;
                sample.view[1]*=projection.focal_y/b->presentation[0].focal_y;
                sample.view[0]+=(projection.center_x-b->presentation[0].center_x)*sample.view[2]/result.camera.focal_x;
                sample.view[1]+=(projection.center_y-b->presentation[0].center_y)*sample.view[2]/result.camera.focal_y;
                result.vertices.emplace(batch.source+i,sample);
            }
        }
    std::unordered_map<uint64_t,const Batch*> sources;
    for(const auto& batch:new_frame.batches)sources.emplace(batch.source,&batch);
    for(const auto& batch:new_frame.batches)if(batch.kind==Subdivision)sample_derived(batch.source,sources,result);
    split.lap(S_POST);
    result.alpha=alpha;return !result.vertices.empty();
}
// ---- PSX_X_INTERP_FAST: same samples, less work per sample --------------------------------------
// OFF (default): geometry_samples above, unchanged. ON: per-frame work (camera reference, vertex
// table, source objects) is kept with the frame and reused when it becomes the older frame of the
// next pair, and per-pair work (cameras, both sealed scenes, identities) is kept for every further
// alpha of the same pair (display-rate presents), so a repeated alpha only re-samples the scenes.
// VERIFY: ON, and every sample is also computed by the original path and compared field by field
// ([interp-fast] mismatch lines, counters in [interp-split]); the ON result is the one shown.
// Output is bit-identical by construction: the same functions run on the same inputs in the same
// order; only the containers (sorted vectors instead of std::map) and the reuse differ.
std::atomic<int> interp_fast_mode{0}; // 0 OFF, 1 ON, 2 VERIFY
std::atomic<uint64_t> interp_fast_builds{0},interp_fast_reuses{0},interp_fast_compares{0},interp_fast_mismatches{0};
const char* interp_fast_name(int mode) {return mode==1?"ON":mode==2?"VERIFY":"OFF";}
int interp_fast_parse(const char* value) {
    if(!value || !*value || !std::strcmp(value,"0") || !std::strcmp(value,"off"))return 0;
    if(!std::strcmp(value,"1") || !std::strcmp(value,"on"))return 1;
    if(!std::strcmp(value,"2") || !std::strcmp(value,"verify"))return 2;
    return -1;
}
struct FastObject {bool ok=false;PsxPresentationObject object{};PsxPresentationVertex vertex{};};
struct FastEmit {uint64_t source;const Batch* batch;unsigned corner;uint32_t slot;};
// The camera fields source_object reads, compared without struct padding.
bool same_camera(const PsxPresentationCamera& a,const double ai[9],const PsxPresentationCamera& b,const double bi[9]) {
    return !std::memcmp(&a.pose,&b.pose,sizeof a.pose) && a.focal_x==b.focal_x && a.focal_y==b.focal_y &&
        a.center_x==b.center_x && a.center_y==b.center_y && a.near_z==b.near_z &&
        !std::memcmp(a.view_linear,b.view_linear,sizeof a.view_linear) && a.flags==b.flags &&
        !std::memcmp(ai,bi,9*sizeof(double));
}
struct FastFrame {
    const Frame* frame=nullptr;uint64_t serial=0,epoch=0;size_t batch_count=0,packet_count=0;
    uint64_t used=0;
    const Batch* ref=nullptr;
    // (source, batch index) sorted: the first batch per source = what camera_reference's and
    // geometry_samples' unordered_maps hold (emplace keeps the first). Usually already in order.
    std::vector<std::pair<uint64_t,uint32_t>> sources;
    std::vector<uint8_t> required; // per batch index, for the first batch of each source
    const Batch* find(uint64_t source) const {
        const auto it=std::lower_bound(sources.begin(),sources.end(),std::make_pair(source,uint32_t(0)));
        return it!=sources.end() && it->first==source ? &frame->batches[it->second] : nullptr;
    }
    std::vector<VertexKey> keys;  // unique keys in std::map order (= vertex_map iteration order)
    std::vector<VertexRef> refs;  // per key slot: first batch/corner, ambiguity
    std::vector<FastEmit> emits;  // every admitted (batch, corner) in vertex_map insertion order
    std::vector<uint64_t> derived_tokens; // subdivision sources (what sample_derived can insert)
    bool objects_valid=false;PsxPresentationCamera objects_camera{};double objects_inverse[9]{};
    std::vector<FastObject> objects; // source_object result per slot for objects_camera
    // Per batch (index in frame->batches): matrix_pose(world_root) and camera_lens() results,
    // shared by every vertex of the batch. state bit0/1 = pose known/ok, bit2/3 = lens known/ok.
    std::vector<uint8_t> batch_state;
    std::vector<PsxPresentationPose> batch_pose;
    // PSX_X_INTERP_BONE_POSE: per batch bone pose under objects_camera (state bit4/5 = known/ok; cleared with
    // the objects when the camera or the switch changes).
    std::vector<PsxPresentationPose> batch_bone_pose;bool objects_bone=false;
    struct Lens3 {double v[3];};std::vector<Lens3> batch_lens;
    bool drawn_key=false,own_pose=false; // PSX_X_INTERP_DRAWN_KEY / _OWN_POSE state the vertex table was built with
    bool matches(const Frame& f) const {
        return drawn_key==interp_drawn_key.load(std::memory_order_relaxed) && own_pose==interp_own_pose.load(std::memory_order_relaxed) && frame==&f && serial==f.serial && epoch==f.epoch && batch_count==f.batches.size() && packet_count==f.packets.size();
    }
};
FastFrame fast_frames[3];
uint64_t fast_clock=0;
struct DescDiag {bool on=false;uint32_t lo=0,hi=0,last_kind=0,last_dom=0;uint64_t last_life=0,batches=0,b_admit=0,b_lens=0,b_camera=0,b_proj=0,slots=0,paired=0,no_old=0,d_life=0,d_asset=0,d_inst=0,d_other=0,native=0,not_ok=0,win=0,line=0,jn=0,jfar=0,tbig=0,jline=0;double jsum=0,jmax=0,tmax=0;struct Per {uint64_t v[5]={};};std::map<uint32_t,Per> per;};
DescDiag desc_diag;
void fast_frame_build(FastFrame& w,const Frame& f) {
    w.frame=&f;w.serial=f.serial;w.epoch=f.epoch;w.batch_count=f.batches.size();w.packet_count=f.packets.size();
    w.drawn_key=interp_drawn_key.load(std::memory_order_relaxed);w.own_pose=interp_own_pose.load(std::memory_order_relaxed);
    w.ref=nullptr;w.sources.clear();w.keys.clear();w.refs.clear();w.emits.clear();w.derived_tokens.clear();
    w.objects_valid=false;w.objects.clear();
    w.batch_state.assign(f.batches.size(),0);w.batch_pose.resize(f.batches.size());w.batch_bone_pose.resize(f.batches.size());w.batch_lens.resize(f.batches.size());
    // camera_reference(), with the source table kept for sample_derived.
    w.sources.resize(f.batches.size());
    for(size_t i=0;i<f.batches.size();++i)w.sources[i]={f.batches[i].source,uint32_t(i)};
    if(!std::is_sorted(w.sources.begin(),w.sources.end()))std::sort(w.sources.begin(),w.sources.end());
    {
        // A batch is required when a packet token (or a required subdivision's parent) equals
        // its source; marking the first batch of that source is the same membership test.
        w.required.assign(f.batches.size(),0);
        std::vector<uint64_t> pending;
        for(const auto& packet:f.packets)for(uint64_t token:packet.source)
            if(token)pending.push_back(token&~uint64_t(3));
        while(!pending.empty()) {
            const uint64_t id=pending.back();pending.pop_back();
            const Batch* found=w.find(id);
            if(!found)continue;
            uint8_t& mark=w.required[size_t(found-f.batches.data())];
            if(mark)continue;
            mark=1;
            if(found->kind==Subdivision)
                for(uint64_t token:found->parents)if(token)pending.push_back(token&~uint64_t(3));
        }
        for(const auto& batch:f.batches)
            if(batch.root_domain==1 && batch.lifetime) {
                const Batch* first=w.find(batch.source);
                if(first && w.required[size_t(first-f.batches.data())]) {w.ref=&batch;break;}
            }
    }
    for(size_t i=0;i<w.sources.size();++i)
        if((!i || w.sources[i-1].first!=w.sources[i].first) && f.batches[w.sources[i].second].kind==Subdivision)
            w.derived_tokens.push_back(w.sources[i].first);
    if(!w.ref)return;
    const Batch& ref=*w.ref;
    // vertex_map(): same admission and first-wins/ambiguity rules, sorted vector instead of std::map.
    struct Entry {VertexKey key;uint32_t order;};
    std::vector<Entry> entries;const bool own_pose=w.own_pose;
    for(const auto& b:f.batches) {
        if(desc_diag.on && b.descriptor>=desc_diag.lo && b.descriptor<=desc_diag.hi) {
            ++desc_diag.batches;
            if(!admitted_source(b,own_pose)) {++desc_diag.b_admit;desc_diag.last_kind=b.kind;desc_diag.last_dom=b.root_domain;desc_diag.last_life=b.lifetime;}
            else if(std::memcmp(b.lens,ref.lens,sizeof b.lens))++desc_diag.b_lens;
            else if(std::memcmp(b.camera,ref.camera,sizeof b.camera))++desc_diag.b_camera;
            else if(std::memcmp(b.projection,ref.projection,sizeof b.projection))++desc_diag.b_proj;
        }
        if(!admitted_source(b,own_pose) ||
            std::memcmp(b.lens,ref.lens,sizeof b.lens) ||
            std::memcmp(b.camera,ref.camera,sizeof b.camera) || std::memcmp(b.projection,ref.projection,sizeof b.projection))continue;
        for(unsigned i=0;i<b.vertex_count;++i) {
            if(!(b.presentation_valid&(1u<<i)))continue;
            entries.push_back({vertex_key(b,i),uint32_t(w.emits.size())});
            w.emits.push_back({b.source+i,&b,i,0});
        }
    }
    std::stable_sort(entries.begin(),entries.end(),[](const Entry& x,const Entry& y) {return x.key<y.key;});
    for(size_t i=0;i<entries.size();++i) {
        const FastEmit& e=w.emits[entries[i].order];
        const bool is_drawn=w.drawn_key && w.required[size_t(e.batch-f.batches.data())];
        if(!i || entries[i-1].key<entries[i].key) {
            w.keys.push_back(entries[i].key);w.refs.push_back(VertexRef{e.batch,e.corner,false,is_drawn});
        } else {
            VertexRef& first=w.refs.back();
            merge_vertex_ref(first,*e.batch,e.corner,same_vertex_data(*e.batch,e.corner,*first.batch,first.corner),is_drawn,w.drawn_key);
        }
        w.emits[entries[i].order].slot=uint32_t(w.keys.size()-1);
    }
}
FastFrame& fast_frame(const Frame& f,const FastFrame* keep) {
    ++fast_clock;
    for(auto& w:fast_frames)if(w.matches(f)) {w.used=fast_clock;return w;}
    FastFrame* victim=nullptr;
    for(auto& w:fast_frames)if(&w!=keep && (!victim || w.used<victim->used))victim=&w;
    fast_frame_build(*victim,f);victim->used=fast_clock;return *victim;
}
// source_object() for every slot of a frame under one camera (kept until the camera differs).
// source_object() with the per-batch matrix_pose/camera_lens results cached; same order of checks.
bool fast_source_object(FastFrame& w,const VertexRef& source,const PsxPresentationCamera& camera,const double inverse_view[9],
    PsxPresentationObject& object,PsxPresentationVertex& vertex) {
    if(source.ambiguous)return false;
    const Batch& b=*source.batch;const unsigned corner=source.corner;
    const size_t index=size_t(&b-w.frame->batches.data());uint8_t& state=w.batch_state[index];
    object={};object.lifetime=b.lifetime;
    object.topology=uint64_t(b.asset)<<32 | b.bone;
    object.pose.rotation[0]=1;for(unsigned i=0;i<3;++i)object.pose.scale[i]=1;
    const bool own=(b.kind==Skeletal || b.kind==Rigid) && !b.root_domain && b.lifetime && w.own_pose;
    if(b.root_domain) {
        if(!(state&1)) {
            PsxPresentationPose pose=object.pose;
            state|=1|(matrix_pose(b.world_root,false,pose)?2:0);w.batch_pose[index]=pose;
        }
        if(!(state&2))return false;
        object.pose=w.batch_pose[index];
    } else if(!own)object.flags|=PSX_PRESENTATION_NATIVE;
    if(!b.lifetime)object.flags|=PSX_PRESENTATION_NATIVE;
    const int16_t input[3]={int16_t(b.input[corner*2]),int16_t(b.input[corner*2]>>16),int16_t(b.input[corner*2+1])};
    double view[3],world[3],local[3];
    if(!(state&4)) {double lens[3];state|=4|(camera_lens(b,lens)?8:0);for(unsigned i=0;i<3;++i)w.batch_lens[index].v[i]=lens[i];}
    if(!(state&8))return false;
    const double* lens=w.batch_lens[index].v;
    for(unsigned row=0;row<3;++row) {
        view[row]=int32_t(b.matrix[5+row]);
        for(unsigned col=0;col<3;++col) {
            const unsigned index=row*3+col;
            view[row]+=double(int16_t(b.matrix[index/2]>>((index&1)*16)))*input[col]/4096.0;
        }
        view[row]/=lens[row];
    }
    double calibrated[3]={};
    for(unsigned row=0;row<3;++row)for(unsigned col=0;col<3;++col)
        calibrated[row]+=inverse_view[row*3+col]*view[col];
    if(!psx_presentation_pose_point(&camera.pose,calibrated,0,world))return false;
    if(own || (b.kind==Skeletal && b.root_domain && b.lifetime && w.objects_bone)) {
        if(!(state&16)) {
            PsxPresentationPose bone;const bool ok=bone_world_pose(b,camera,inverse_view,lens,bone);
            state|=16|(ok?32:0);if(ok)w.batch_bone_pose[index]=bone;
            ++(ok?bone_pose_used:bone_pose_fail);
        }
        if(own) {if(!(state&32))return false;object.pose=w.batch_bone_pose[index];}
        else if(state&32) {object.pose=w.batch_bone_pose[index];object.topology=~object.topology;}
    }
    if(!psx_presentation_pose_point(&object.pose,world,1,local))return false;
    vertex={};for(unsigned k=0;k<3;++k)vertex.position[k]=local[k];vertex.rgba=0xFFFFFFFFu;
    object.vertex_count=3;return true;
}
void fast_objects(FastFrame& w,const PsxPresentationCamera& camera,const double inverse[9]) {
    const bool bone=interp_bone_pose.load(std::memory_order_relaxed);
    if(w.objects_valid && w.objects_bone==bone && same_camera(w.objects_camera,w.objects_inverse,camera,inverse))return;
    w.objects_bone=bone;
    for(auto& state:w.batch_state)state&=uint8_t(~48u); // bone poses depend on the camera
    w.objects.resize(w.keys.size());
    for(size_t slot=0;slot<w.keys.size();++slot) {
        FastObject& out=w.objects[slot];
        out.ok=fast_source_object(w,w.refs[slot],camera,inverse,out.object,out.vertex);
    }
    w.objects_camera=camera;std::memcpy(w.objects_inverse,inverse,sizeof w.objects_inverse);w.objects_valid=true;
}
struct FastScene {
    PsxPresentationScene* scene=nullptr;uint32_t cap=0;
    // Capacity only bounds appends (never exceeded: at most one append per new key)
    // and sizes the lookup table; it does not change any sampled value.
    PsxPresentationScene* get(uint32_t need) {
        if(scene && cap>=need)return scene;
        psx_presentation_scene_destroy(scene);scene=psx_presentation_scene_create(need,need*3,1,4);
        cap=scene?need:0;return scene;
    }
    ~FastScene() {psx_presentation_scene_destroy(scene);}
};
struct FastPair {
    bool valid=false;
    const Frame* old_frame=nullptr;const Frame* new_frame=nullptr;
    uint64_t old_serial=0,new_serial=0,old_epoch=0,new_epoch=0;size_t old_batches=0,new_batches=0;
    const char* error=nullptr; // build failure, reported for every alpha of the pair
    bool have_linear=false;int16_t camera_linear[9]{},old_camera_linear[9]{},lens_linear[9]{};
    // PSX_X_INTERP_REPROJECT: the newer frame's camera of a successfully built pair.
    bool reproject_ok=false;PsxPresentationCamera new_camera{};double new_inverse[9]{};
    PsxPresentationCamera old_camera{};double old_inverse[9]{}; // PSX_X_INTERP_SWING_TRAIL: older frame's camera
    FastScene old_scene,new_scene;
    const Batch* b=nullptr;FastFrame* frame=nullptr;
    uint32_t objects=0;
    std::vector<uint32_t> identity; // per new-frame slot, 0 = no object
    std::vector<PsxPresentationSample> samples;
    GeometrySamples result;bool mapped=false;
    std::vector<PsxPresentationSample*> targets; // per emit: the map entry it owns (first wins), or null
    std::vector<uint64_t> derived; // subdivision tokens absent after the emits: what sample_derived may add
} fast_pair;
// No reset hook is needed: a session/state reset clears frames (serial 0, no batches) and bumps the
// source epoch, so no cached frame or pair can match again; cached pointers are only followed after a match.
bool fast_pair_matches(const FastPair& p,const Frame& o,const Frame& n) {
    return p.valid && p.old_frame==&o && p.new_frame==&n && p.old_serial==o.serial && p.new_serial==n.serial &&
        p.old_epoch==o.epoch && p.new_epoch==n.epoch && p.old_batches==o.batches.size() && p.new_batches==n.batches.size();
}
// diag (PSX_X_DIAG_DESC=<lo>-<hi>, hex descriptor range; OFF unless set): pairing outcome of the vertex slots whose
// batch descriptor is in the range, per 5 s: [diag-desc] slots paired no_old(lifetime/asset/instance/other differ)
// native not_ok, plus at most 2 lines/s describing one unpaired slot (new key vs the old key of the same descriptor+vertex).
void desc_diag_init() {
    static bool done=false;if(done)return;done=true;
    const char* v=std::getenv("PSX_X_DIAG_DESC");
    if(v && std::sscanf(v,"%x-%x",&desc_diag.lo,&desc_diag.hi)==2)desc_diag.on=true;
    std::fprintf(stderr,"[diag-desc] PSX_X_DIAG_DESC %s %08X-%08X (diag)%c",desc_diag.on?"ON":"OFF",desc_diag.lo,desc_diag.hi,10);
}
void desc_diag_slot(const FastFrame& of,const FastFrame& nf,size_t slot,bool ok,bool native,bool paired) {
    DescDiag& d=desc_diag;const Batch& b=*nf.refs[slot].batch;
    if(b.descriptor<d.lo || b.descriptor>d.hi)return;
    ++d.slots;auto& pd=d.per[b.descriptor].v;++pd[0];
    if(!ok) {++d.not_ok;return;}
    if(native)++pd[4];else if(!paired)++pd[1];
    if(native) {++d.native;return;}
    if(paired) {++d.paired;return;}
    ++d.no_old;
    const VertexKey& key=nf.keys[slot];const VertexRef* best=nullptr;
    for(size_t j=0;j<of.keys.size();++j)
        if(std::get<1>(of.keys[j])==std::get<1>(key) && std::get<4>(of.keys[j])==std::get<4>(key) && std::get<5>(of.keys[j])==std::get<5>(key)) {best=&of.refs[j];break;}
    if(!best) {++d.d_other;return;}
    const Batch& o=*best->batch;
    if(o.lifetime!=b.lifetime)++d.d_life;else if(o.asset!=b.asset)++d.d_asset;else if(o.instance!=b.instance)++d.d_inst;else ++d.d_other;
    const uint64_t now=SDL_GetTicks();
    if(now-d.line>=500) {d.line=now;
        std::fprintf(stderr,"[diag-desc] t=%.3fs unpaired desc=%08X vtx=%u new(life=%llX asset=%08X inst=%u bone=%u dom=%u) old(life=%llX asset=%08X inst=%u bone=%u dom=%u)%c",
            now/1000.0,b.descriptor,std::get<4>(key),(unsigned long long)b.lifetime,b.asset,b.instance,b.bone,b.root_domain,
            (unsigned long long)o.lifetime,o.asset,o.instance,o.bone,o.root_domain,10);}
}
void desc_diag_jump(const Batch& b,const PsxPresentationObject& n,const PsxPresentationVertex& nv,const PsxPresentationObject& o,const PsxPresentationVertex& ov) {
    DescDiag& d=desc_diag;if(b.descriptor<d.lo || b.descriptor>d.hi)return;
    double wn[3],wo[3];
    if(!psx_presentation_pose_point(&n.pose,nv.position,0,wn) || !psx_presentation_pose_point(&o.pose,ov.position,0,wo))return;
    const double dist=std::sqrt((wn[0]-wo[0])*(wn[0]-wo[0])+(wn[1]-wo[1])*(wn[1]-wo[1])+(wn[2]-wo[2])*(wn[2]-wo[2]));
    double dot=0;for(unsigned i=0;i<4;++i)dot+=n.pose.rotation[i]*o.pose.rotation[i];
    const double turn=2*std::acos(std::min(1.0,std::abs(dot)))*57.29578;
    ++d.jn;d.jsum+=dist;if(dist>d.jmax)d.jmax=dist;auto& pd=d.per[b.descriptor].v;if(dist>256) {++d.jfar;++pd[2];}if(turn>d.tmax)d.tmax=turn;if(turn>90) {++d.tbig;++pd[3];}
    if(dist>256) {const uint64_t now=SDL_GetTicks();if(now-d.jline>=250) {d.jline=now;
        std::fprintf(stderr,"[diag-desc] t=%.3fs jump %.0f units desc=%08X inst=%u life=%llX old_world=(%.0f,%.0f,%.0f) new_world=(%.0f,%.0f,%.0f) turn=%.1f%c",now/1000.0,dist,b.descriptor,b.instance,
            (unsigned long long)b.lifetime,wo[0],wo[1],wo[2],wn[0],wn[1],wn[2],turn,10);}}
}
void desc_diag_report() {
    DescDiag& d=desc_diag;const uint64_t now=SDL_GetTicks();if(!d.win)d.win=now;
    if(now-d.win<5000)return;d.win=now;
    std::fprintf(stderr,"[diag-desc] t=%.1fs slots=%llu paired=%llu no_old=%llu (lifetime %llu asset %llu instance %llu other %llu) native=%llu not_ok=%llu%c",now/1000.0,
        (unsigned long long)d.slots,(unsigned long long)d.paired,(unsigned long long)d.no_old,(unsigned long long)d.d_life,(unsigned long long)d.d_asset,
        (unsigned long long)d.d_inst,(unsigned long long)d.d_other,(unsigned long long)d.native,(unsigned long long)d.not_ok,10);
    std::fprintf(stderr,"[diag-desc] t=%.1fs batches=%llu not_admitted=%llu (last kind=%u dom=%u life=%llX) lens=%llu camera=%llu projection=%llu%c",now/1000.0,
        (unsigned long long)d.batches,(unsigned long long)d.b_admit,d.last_kind,d.last_dom,(unsigned long long)d.last_life,
        (unsigned long long)d.b_lens,(unsigned long long)d.b_camera,(unsigned long long)d.b_proj,10);
    std::fprintf(stderr,"[diag-desc] t=%.1fs paired vertex world step: n=%llu mean=%.1f max=%.1f >256=%llu | pose turn max=%.1f deg >90=%llu%c",now/1000.0,
        (unsigned long long)d.jn,d.jn?d.jsum/d.jn:0.0,d.jmax,(unsigned long long)d.jfar,d.tmax,(unsigned long long)d.tbig,10);
    {std::fprintf(stderr,"[diag-desc] t=%.1fs per desc slots/no_old/far/turn90/native:",now/1000.0);
     for(const auto& e:d.per)std::fprintf(stderr," %08X:%llu/%llu/%llu/%llu/%llu",e.first,(unsigned long long)e.second.v[0],(unsigned long long)e.second.v[1],
         (unsigned long long)e.second.v[2],(unsigned long long)e.second.v[3],(unsigned long long)e.second.v[4]);
     std::fprintf(stderr,"%c",10);d.per.clear();}
    d.jn=d.jfar=d.tbig=0;d.jsum=d.jmax=d.tmax=0;
    d.batches=d.b_admit=d.b_lens=d.b_camera=d.b_proj=0;
    d.slots=d.paired=d.no_old=d.d_life=d.d_asset=d.d_inst=d.d_other=d.native=d.not_ok=0;
}
void fast_pair_build(FastPair& p,const Frame& old_frame,const Frame& new_frame) {
    desc_diag_init();
    p.valid=true;p.old_frame=&old_frame;p.new_frame=&new_frame;p.old_serial=old_frame.serial;p.new_serial=new_frame.serial;
    p.old_epoch=old_frame.epoch;p.new_epoch=new_frame.epoch;p.old_batches=old_frame.batches.size();p.new_batches=new_frame.batches.size();
    p.error=nullptr;p.have_linear=false;p.reproject_ok=false;p.b=nullptr;p.frame=nullptr;p.objects=0;p.identity.clear();
    p.result.vertices.map->clear();p.result.camera={};p.mapped=false;p.targets.clear();p.derived.clear();
    ++interp_fast_builds;
    SplitClock split;
    const auto fail=[&](const char* reason) {p.error=reason;};
    FastFrame& nf=fast_frame(new_frame,nullptr);
    FastFrame& of=fast_frame(old_frame,&nf);
    split.lap(S_CAMREF);
    const Batch* a=of.ref,*b=nf.ref;
    if(!a || !b) {camera_ref_miss_diag(a ? new_frame : old_frame,a ? "new" : "old");
        return fail("missing original world-camera composition binding");}
    p.have_linear=true;
    for(unsigned i=0;i<9;++i) {
        p.camera_linear[i]=int16_t(b->camera[i/2]>>((i&1)*16));
        p.old_camera_linear[i]=int16_t(a->camera[i/2]>>((i&1)*16));
        p.lens_linear[i]=int16_t(b->lens[i/2]>>((i&1)*16));
    }
    if(old_frame.serial>=new_frame.serial)return fail("source submissions not ordered");
    PsxPresentationCamera old_camera{},new_camera{};
    if(!frame_camera(*a,old_camera))return fail("old camera is not a qualified rigid transform");
    if(!frame_camera(*b,new_camera))return fail("new camera is not a qualified rigid transform");
    if(old_camera.flags!=new_camera.flags) {
        old_camera={};new_camera={};
        if(!frame_camera(*a,old_camera,true))return fail("old camera is not a qualified rigid transform");
        if(!frame_camera(*b,new_camera,true))return fail("new camera is not a qualified rigid transform");
    }
    {
        double distance=0,dot=0;
        for(unsigned i=0;i<3;++i) {const double d=new_camera.pose.position[i]-old_camera.pose.position[i];distance+=d*d;}
        double na=0,nb=0;
        for(unsigned i=0;i<4;++i) {
            dot+=old_camera.pose.rotation[i]*new_camera.pose.rotation[i];
            na+=old_camera.pose.rotation[i]*old_camera.pose.rotation[i];nb+=new_camera.pose.rotation[i]*new_camera.pose.rotation[i];
        }
        if(na>0 && nb>0)dot/=std::sqrt(na*nb);
        const double turn=2*std::acos(std::min(1.0,std::abs(dot)));
        if(interp_scene_cut(old_frame,new_frame,old_camera,new_camera,std::sqrt(distance),turn))return fail("scene camera cut");
        if(std::sqrt(distance)>1536 || turn>0.7854)return fail("camera cut");
    }
    double old_inverse[9]={1,0,0,0,1,0,0,0,1},new_inverse[9]={1,0,0,0,1,0,0,0,1};
    if((old_camera.flags && !inverse_linear(old_camera.view_linear,old_inverse)) ||
        (new_camera.flags && !inverse_linear(new_camera.view_linear,new_inverse)))return fail("singular camera view adjustment");
    split.lap(S_CAMERA);
    if(nf.keys.empty() || nf.keys.size()>24576)return fail("no bounded vertices in camera domain");
    const uint32_t cap=uint32_t(nf.keys.size());
    PsxPresentationScene* old_scene=p.old_scene.get(cap);PsxPresentationScene* new_scene=p.new_scene.get(cap);
    if(!old_scene || !new_scene ||
        !psx_presentation_scene_begin(old_scene,old_frame.epoch,old_frame.serial,&old_camera) ||
        !psx_presentation_scene_begin(new_scene,new_frame.epoch,new_frame.serial,&new_camera))return fail("scene camera ingestion failed");
    const uint32_t dummy=0xFFFFFFFFu;uint32_t resource;
    if(!psx_presentation_scene_resource(old_scene,&dummy,4,&resource) ||
        !psx_presentation_scene_resource(new_scene,&dummy,4,&resource))return fail("scene resource ingestion failed");
    fast_objects(nf,new_camera,new_inverse);
    // The older frame's objects were made when it was the newer frame; reuse them when its
    // camera is the same (it normally is), else compute only the slots this pair needs.
    const bool old_cached=of.objects_valid && of.objects_bone==nf.objects_bone && same_camera(of.objects_camera,of.objects_inverse,old_camera,old_inverse);
    p.identity.assign(nf.keys.size(),0);
    uint32_t next=1;size_t j=0;
    for(size_t slot=0;slot<nf.keys.size();++slot) {
        const FastObject& made=nf.objects[slot];
        if(!made.ok) {if(desc_diag.on)desc_diag_slot(of,nf,slot,false,false,false);continue;}
        PsxPresentationObject object=made.object;object.identity=next;
        PsxPresentationVertex vertices[3]={made.vertex,made.vertex,made.vertex};object.vertices=vertices;
        if(!psx_presentation_scene_append(new_scene,&object))return fail("new source object ingestion failed");
        p.identity[slot]=next++;
        const VertexKey& key=nf.keys[slot];
        while(j<of.keys.size() && of.keys[j]<key)++j;
        if(desc_diag.on)desc_diag_slot(of,nf,slot,true,(object.flags&PSX_PRESENTATION_NATIVE)!=0,j<of.keys.size() && !(key<of.keys[j]));
        if(j<of.keys.size() && !(key<of.keys[j]) && !(object.flags&PSX_PRESENTATION_NATIVE)) {
            bool ok;
            if(old_cached) {
                ok=of.objects[j].ok;
                if(ok) {object=of.objects[j].object;vertices[0]=vertices[1]=vertices[2]=of.objects[j].vertex;}
            } else ok=source_object(of.refs[j],old_camera,old_inverse,object.identity,object,vertices);
            if(ok) {
                if(desc_diag.on)desc_diag_jump(*nf.refs[slot].batch,made.object,made.vertex,object,vertices[0]);
                object.identity=p.identity[slot];object.vertices=vertices;
                if(!psx_presentation_scene_append(old_scene,&object))return fail("old source object ingestion failed");
            }
        }
    }
    if(desc_diag.on)desc_diag_report();
    if(next==1 || !psx_presentation_scene_seal(old_scene) || !psx_presentation_scene_seal(new_scene))return fail("no qualified sealed objects");
    p.objects=next-1;p.b=b;p.frame=&nf;
    p.reproject_ok=true;p.new_camera=new_camera;std::memcpy(p.new_inverse,new_inverse,sizeof p.new_inverse);
    p.old_camera=old_camera;std::memcpy(p.old_inverse,old_inverse,sizeof p.old_inverse);
    split.lap(S_SCENE);
}
// sample_derived() with the frame's sorted source table instead of an unordered_map.
bool fast_sample_derived(uint64_t token,const FastFrame& frame,GeometrySamples& result,unsigned depth=0) {
    if(result.vertices.count(token))return true;
    if(depth>8 || (token&3))return false;
    const Batch* found=frame.find(token);
    if(!found || found->kind!=Subdivision)return false;
    const Batch& edge=*found;
    for(uint64_t parent:edge.parents)if(!fast_sample_derived(parent,frame,result,depth+1))return false;
    const auto a=result.vertices.at(edge.parents[0]),b=result.vertices.at(edge.parents[1]);
    if(a.view[2]<=0 || b.view[2]<=0)return false;
    if(edge.edge_style==3) {
        // PSX_X_INTERP_WATER_BIND: the original screen-space water wobble of this vertex (newer frame).
        PsxPresentationSample out=a;
        out.view[0]+=double(int32_t(edge.local[0]))*a.view[2]/result.camera.focal_x;
        out.view[1]+=double(int32_t(edge.local[1]))*a.view[2]/result.camera.focal_y;
        result.vertices.emplace(token,out);++result.derived;return true;
    }
    const double za=std::max(164.0,a.view[2]),zb=std::max(164.0,b.view[2]);
    PsxPresentationSample out{};out.view[2]=(za+zb)*.5;
    for(unsigned k=0;k<2;++k)out.view[k]=(a.view[k]*za/a.view[2]+b.view[k]*zb/b.view[2])*.5;
    const double ax=a.view[0]/a.view[2],bx=b.view[0]/b.view[2];
    const double ay=a.view[1]/a.view[2],by=b.view[1]/b.view[2];
    const int bias_x=edge.edge_style==1 ? ay<by : edge.edge_style==2 ? by<ay : 0;
    const int bias_y=edge.edge_style==1 ? bx<ax : edge.edge_style==2 ? ax<bx : 0;
    out.view[0]+=bias_x*out.view[2]/result.camera.focal_x;
    out.view[1]+=bias_y*out.view[2]/result.camera.focal_y;
    out.interpolated=a.interpolated && b.interpolated;
    result.vertices.emplace(token,out);++result.derived;return true;
}
// Returns the pair's persistent samples (valid until the next call); result->error on failure.
bool fast_geometry_samples(const Frame& old_frame,const Frame& new_frame,double alpha,const GeometrySamples*& out) {
    FastPair& p=fast_pair;
    if(!fast_pair_matches(p,old_frame,new_frame))fast_pair_build(p,old_frame,new_frame);
    else ++interp_fast_reuses;
    GeometrySamples& result=p.result;out=&result;
    result.paired=0;result.derived=0;result.alpha=1;result.error="unknown geometry failure";
    if(p.have_linear) {
        std::memcpy(result.camera_linear,p.camera_linear,sizeof p.camera_linear);
        std::memcpy(result.old_camera_linear,p.old_camera_linear,sizeof p.old_camera_linear);
        std::memcpy(result.lens_linear,p.lens_linear,sizeof p.lens_linear);
    }
    else std::memset(result.camera_linear,0,sizeof result.camera_linear),std::memset(result.old_camera_linear,0,sizeof result.old_camera_linear),
        std::memset(result.lens_linear,0,sizeof result.lens_linear);
    if(p.error) {result.error=p.error;result.vertices.map->clear();p.mapped=false;return false;}
    SplitClock split;
    p.samples.resize(size_t(p.objects)*3);
    if(!psx_presentation_scene_sample(p.old_scene.scene,p.new_scene.scene,alpha,&result.camera,p.samples.data(),uint32_t(p.samples.size()))) {
        result.error="geometry sample failed";result.vertices.map->clear();p.mapped=false;return false;
    }
    split.lap(S_SAMPLE);
    for(uint32_t i=0;i<p.objects;++i)if(p.samples[size_t(i)*3].interpolated)++result.paired;
    const Batch* b=p.b;const FastFrame& nf=*p.frame;
    if(!p.mapped) {
        result.vertices.map->clear();result.vertices.map->reserve(nf.emits.size()+nf.derived_tokens.size());
        p.targets.assign(nf.emits.size(),nullptr);
    } else for(uint64_t token:p.derived)result.vertices.map->erase(token);
    for(size_t e=0;e<nf.emits.size();++e) {
        const FastEmit& emit=nf.emits[e];const uint32_t id=p.identity[emit.slot];
        if(!id)continue;
        if(p.mapped && !p.targets[e])continue;
        auto sample=p.samples[size_t(id-1)*3];
        const auto& projection=emit.batch->presentation[emit.corner];
        sample.view[0]*=projection.focal_x/b->presentation[0].focal_x;
        sample.view[1]*=projection.focal_y/b->presentation[0].focal_y;
        sample.view[0]+=(projection.center_x-b->presentation[0].center_x)*sample.view[2]/result.camera.focal_x;
        sample.view[1]+=(projection.center_y-b->presentation[0].center_y)*sample.view[2]/result.camera.focal_y;
        if(p.mapped) *p.targets[e]=sample;
        else {
            const auto inserted=result.vertices.emplace(emit.source,sample);
            if(inserted.second)p.targets[e]=&inserted.first->second;
        }
    }
    if(!p.mapped)for(uint64_t token:nf.derived_tokens)if(!result.vertices.count(token))p.derived.push_back(token);
    p.mapped=true;
    for(const auto& batch:new_frame.batches)if(batch.kind==Subdivision)fast_sample_derived(batch.source,nf,result);
    split.lap(S_POST);
    result.alpha=alpha;return !result.vertices.empty();
}
// VERIFY: field-by-field equality with the original path.
bool same_sample(const PsxPresentationSample& x,const PsxPresentationSample& y) {
    return x.identity==y.identity && x.vertex_index==y.vertex_index && x.resource==y.resource &&
        !std::memcmp(x.view,y.view,sizeof x.view) && !std::memcmp(x.uv,y.uv,sizeof x.uv) &&
        x.rgba==y.rgba && x.flags==y.flags && x.interpolated==y.interpolated;
}
const char* fast_compare(bool fast_ok,const GeometrySamples& fast,bool slow_ok,const GeometrySamples& slow) {
    if(fast_ok!=slow_ok)return "result";
    if(!fast_ok)return std::strcmp(fast.error,slow.error)?"error":nullptr;
    if(fast.paired!=slow.paired)return "paired";
    if(fast.derived!=slow.derived)return "derived";
    if(fast.alpha!=slow.alpha)return "alpha";
    if(std::memcmp(fast.camera_linear,slow.camera_linear,sizeof fast.camera_linear) ||
        std::memcmp(fast.old_camera_linear,slow.old_camera_linear,sizeof fast.old_camera_linear) ||
        std::memcmp(fast.lens_linear,slow.lens_linear,sizeof fast.lens_linear))return "linear";
    const double ni[9]={};
    if(!same_camera(fast.camera,ni,slow.camera,ni))return "camera";
    if(fast.vertices.size()!=slow.vertices.size())return "vertex count";
    for(const auto& entry:slow.vertices) {
        const auto found=fast.vertices.find(entry.first);
        if(found==fast.vertices.end())return "vertex key";
        if(!same_sample(found->second,entry.second))return "vertex value";
    }
    return nullptr;
}
// Split report every ~5 s, from the sampling thread itself (same clock as [interp-time]).
void report_split() {
    static uint64_t win_ms=0;const uint64_t now_ms=SDL_GetTicks();
    if(!win_ms)win_ms=now_ms;
    if(now_ms-win_ms<5000)return;
    win_ms=now_ms;
    // n/mean ms/max ms per step of geometry_samples (both paths; a failed step stops the laps).
    static const char* names[S_COUNT]={"camref","camera","vmap","scene","sample","post"};
    std::fprintf(stderr,"[interp-split] t=%.1fs",now_ms/1000.0);
    for(unsigned i=0;i<S_COUNT;++i) {
        auto& s=interp_split[i];const uint64_t n=s.n.load(),ns=s.ns.load();
        std::fprintf(stderr," %s=%llu/%.2f/%.2f",names[i],(unsigned long long)n,n?double(ns)/n/1e6:0.0,double(s.max_ns.load())/1e6);
        s.reset();
    }
    std::fprintf(stderr," | fast=%s builds=%llu reuses=%llu compares=%llu mismatches=%llu\n",
        interp_fast_name(interp_fast_mode.load()),(unsigned long long)interp_fast_builds.exchange(0),
        (unsigned long long)interp_fast_reuses.exchange(0),(unsigned long long)interp_fast_compares.exchange(0),
        (unsigned long long)interp_fast_mismatches.load());
    std::fflush(stderr);
}
// PSX_X_INTERP_REPROJECT (OFF by default; live key PSX_X_INTERP_REPROJECT=0|1). Polygons whose corners carry no
// source token (effects: water ripples/splashes/bubbles, dust, sparks, the swim wake...) are otherwise drawn at the
// newer frame's native screen position in an interpolated image, so they move with the camera at 30 Hz while the
// world around them moves at 60 Hz (they judder against it whenever the camera turns or follows). With the switch
// ON, such a polygon is re-projected through the camera change instead: each native corner (packet XY + PGXP
// fraction, PGXP depth) is lifted into the newer frame's view, then to world, then into the interpolated camera.
// Only the camera motion is interpolated; the effect's own motion stays at the game's 30 Hz. At alpha 1 the result
// is the native position again (round trip). Skipped (left native, as before): HUD packets, partly-sourced
// polygons, any corner without PGXP depth (2D/screen-space prims have none), and pairs without a built camera.
// Corners get synthetic tokens (bit 63 set, never produced by capture) that only this pair's sample table maps.
std::atomic<bool> interp_reproject{false};
std::atomic<uint64_t> reproject_packets{0},reproject_no_depth{0},reproject_fail{0};
// Shift (native -> re-projected screen position, packet pixels) at mid-frame samples: the judder this removes.
std::atomic<uint64_t> reproject_mid_packets{0},reproject_shift_sum_mpx{0},reproject_shift_max_mpx{0},reproject_shift_over1{0};
constexpr uint64_t ReprojectToken=uint64_t(1)<<63;
constexpr double ReprojectMaxShift=48; // packet pixels (384-wide space); larger = refuse, keep native
std::atomic<uint64_t> reproject_guarded{0};
// Native corner (packet-space screen x/y, view depth z) -> view position in camera `to`, via world.
bool reproject_point(const PsxPresentationCamera& from,const double from_inverse[9],const PsxPresentationCamera& to,
    double x,double y,double z,double out[3]) {
    if(!(z>0) || !from.focal_x || !from.focal_y)return false;
    const double view[3]={(x-from.center_x)*z/from.focal_x,(y-from.center_y)*z/from.focal_y,z};
    double calibrated[3]={view[0],view[1],view[2]};
    if(from.flags&PSX_PRESENTATION_CAMERA_VIEW_LINEAR)
        for(unsigned row=0;row<3;++row) {calibrated[row]=0;for(unsigned col=0;col<3;++col)calibrated[row]+=from_inverse[row*3+col]*view[col];}
    double world[3];
    return psx_presentation_pose_point(&from.pose,calibrated,0,world) && psx_presentation_pose_point(&to.pose,world,1,out) &&
        std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}
std::atomic<bool> interp_overlay_prims{false}; // PSX_X_INTERP_OVERLAY_PRIMS, see append_overlay_packets
std::atomic<bool> interp_polylines{false}; // PSX_X_INTERP_POLYLINES, see append_interp_line
std::atomic<uint64_t> polyline_drawn{0};
// PSX_X_INTERP_BILLBOARD (OFF by default; live key PSX_X_INTERP_BILLBOARD=0|1). Water effect quads whose corners
// are copied into the packet through plain LW/SW (no PGXP word lineage, so neither a source token nor a depth):
//  - ripple rings, routine 0x8006FA10: per ring step two RTPS (inner/outer radius of the ring in the effect's own
//    matrix composed with the camera), stored by SWC2 into scratch 0x1F800084 + 4k; each quad = steps i, i+1.
//    Hooks 0x8006FBD8/0x8006FBFC (the two SWC2) record each slot's SXY word and its projected depth (SZ3);
//    hook 0x8006FDAC (packet complete) maps the four packet corners to their slots (word-checked);
//  - screen-space sprites, routine 0x80069920 (one RTPS of the centre, corners = centre +- size/depth):
//    hook 0x80069B6C records the centre depth (SZ3, checked against the routine's copy at 0x1F800004) for all 4.
// In interpolated images each recorded packet's corners are re-projected through the camera change at their
// depth (PSX_X_INTERP_REPROJECT math), so the rings move with the world at 60 Hz. Their own animation stays 30 Hz.
std::atomic<bool> interp_billboard{false};
struct BillboardRecord {uint32_t first,words[4];double depth[4];};
struct BillboardFrame {uint64_t serial=0;std::vector<BillboardRecord> records;};
std::mutex billboard_mutex;
BillboardFrame billboard_frames[4];
std::atomic<uint64_t> bb_recorded{0},bb_rejected{0},bb_used{0},bb_missing{0};
std::atomic<uint64_t> ring_vertices{0},ring_packets{0},ring_rejected{0};
struct RingSlot {uint32_t word=0,depth=0;};
RingSlot ring_slots[64];
void billboard_record(uint32_t packet,const double depth[4]) {
    BillboardRecord r{};r.first=(packet+4)&0xFFFFFFu;
    for(unsigned i=0;i<4;++i) {r.words[i]=psx_mod_read_word(packet+8+8*i);r.depth[i]=depth[i];}
    std::lock_guard<std::mutex> lock(billboard_mutex);
    BillboardFrame& f=billboard_frames[writing->serial&3];
    if(f.serial!=writing->serial){f.serial=writing->serial;f.records.clear();}
    if(f.records.size()<2048){f.records.push_back(r);++bb_recorded;}
}
void billboard_emitted(CPUState* cpu,uint32_t) {
    if(!open || !writing || !interp_billboard.load(std::memory_order_relaxed))return;
    const uint32_t packet=cpu->gpr[11],sz=cpu->gte_data[19]&0xFFFFu;
    if(!ram(packet,40,4) || !sz || psx_mod_read_word(0x1F800004u)!=(sz>>2)){++bb_rejected;return;}
    const double depth[4]={double(sz),double(sz),double(sz),double(sz)};
    billboard_record(packet,depth);
}
void ring_vertex_projected(CPUState* cpu,uint32_t) {
    if(!open || !interp_billboard.load(std::memory_order_relaxed))return;
    const uint32_t slot=(cpu->gpr[18]-0x1F800084u)/4;
    if(cpu->gpr[18]<0x1F800084u || slot>=64){++ring_rejected;return;}
    ring_slots[slot].word=cpu->gte_data[14];ring_slots[slot].depth=cpu->gte_data[19]&0xFFFFu;++ring_vertices;
}
void ring_packet_emitted(CPUState* cpu,uint32_t) {
    if(!open || !writing || !interp_billboard.load(std::memory_order_relaxed))return;
    const uint32_t packet=cpu->gpr[5]-0x24u;
    // Corner sources as the routine reads them: t6, a3-4, a3-8, a3 (scratch slot addresses).
    const uint32_t from[4]={cpu->gpr[14],cpu->gpr[7]-4,cpu->gpr[7]-8,cpu->gpr[7]};
    if(!ram(packet,40,4)){++ring_rejected;return;}
    double depth[4];
    for(unsigned i=0;i<4;++i) {
        const uint32_t slot=(from[i]-0x1F800084u)/4;
        if(from[i]<0x1F800084u || slot>=64 || !ring_slots[slot].depth ||
                ring_slots[slot].word!=psx_mod_read_word(packet+8+8*i)){++ring_rejected;return;}
        depth[i]=double(ring_slots[slot].depth);
    }
    billboard_record(packet,depth);++ring_packets;
}
// PSX_X_INTERP_GADGET_FX (OFF by default; live key PSX_X_INTERP_GADGET_FX=0|1). Gadget effect sprites built the same
// way as the 0x80069920 sprites (one RTPS of the centre, corners = centre +- size/depth, written with plain SW), so
// they carry no source token and no depth. Records the centre depth for all 4 corners into the billboard frames;
// the packets are then re-projected through the camera change like PSX_X_INTERP_BILLBOARD records:
//  - Super Hoop sparkles, routine 0x8006DD..: RTPS 0x8006DE10, SZ3>>2 stored at s3+4; hook 0x8006DFC4 (packet
//    complete, packet = s2-0x24; checked: SZ3>>2 == word s3+4);
//  - Slingback Shooter aim reticle, routine 0x8004B1..: RTPS via 0x80031330 (SXY to sp+0x18); hook 0x8004B454
//    (packet complete, packet = t1; checked: SXY2 == word sp+0x18).
// Their own animation stays 30 Hz (logic rate); only the camera-relative motion becomes 60 Hz.
std::atomic<bool> interp_gadget_fx{false};
std::atomic<uint64_t> gfx_recorded{0},gfx_rejected{0};
void hoop_sparkle_emitted(CPUState* cpu,uint32_t) {
    if(!open || !writing || !interp_gadget_fx.load(std::memory_order_relaxed))return;
    const uint32_t packet=cpu->gpr[18]-0x24u,sz=cpu->gte_data[19]&0xFFFFu;
    if(!ram(packet,40,4) || !ram(cpu->gpr[19]+4,4,4) || !sz || psx_mod_read_word(cpu->gpr[19]+4)!=(sz>>2)){++gfx_rejected;return;}
    const double depth[4]={double(sz),double(sz),double(sz),double(sz)};
    billboard_record(packet,depth);++gfx_recorded;
}
void sling_reticle_emitted(CPUState* cpu,uint32_t) {
    if(!open || !writing || !interp_gadget_fx.load(std::memory_order_relaxed))return;
    const uint32_t packet=cpu->gpr[9],sz=cpu->gte_data[19]&0xFFFFu,centre=cpu->gpr[29]+0x18u;
    if(!ram(packet,40,4) || !ram(centre,4,4) || !sz || psx_mod_read_word(centre)!=cpu->gte_data[14]){++gfx_rejected;return;}
    const double depth[4]={double(sz),double(sz),double(sz),double(sz)};
    billboard_record(packet,depth);++gfx_recorded;
}
// PSX_X_INTERP_SWING_TRAIL (OFF by default; live key PSX_X_INTERP_SWING_TRAIL=0|1). The Stun Club swing trail is a
// history ring (0x800B8AB4, 12 entries of 20 bytes: two world points = blade base/tip + a life byte; head index at
// 0x800B8AB0), pushed once per logic tick by 0x8001F8B0 and drawn by 0x8001F954 as untextured semi-transparent
// gouraud quads (0x3A) between consecutive entries, newest first. The quads carry no source token (world points
// through the world camera, so PGXP depth only). Natively the whole newest segment appears at once each tick, so in
// interpolated images the trail head sat at the NEW blade while the blade itself was drawn mid-swing (the trail led
// the club and snapped forward every tick).
// Hook 0x8001FB10 (quad complete; a1 = cmd+0x1C, s1 = newer entry, corners 0/1 = s1 base/tip, 2/3 = older entry)
// records the four corner depths (SZ0..SZ3) and whether s1 is the ring head. In interpolated images every trail
// quad is re-projected through the camera change at its depth; in the head quad the two newest corners are moved
// from the older frame's head to the newer one (base linear, base->tip direction slerped in view space), so the
// head follows the interpolated blade and the newest segment grows in instead of popping. No added latency, no
// extra polygons (at alpha 0 the new segment has zero width; the older segments are the same world points).
std::atomic<bool> interp_swing_trail{false};
std::atomic<bool> trail_capture_diag{false}; // PSX_X_GADGET_DIAG: record trail quads even with the switch OFF (tracker)
struct TrailRecord {uint32_t first,words[4];double depth[4];bool head;};
struct TrailFrame {uint64_t serial=0;std::vector<TrailRecord> records;};
TrailFrame trail_frames[4];
std::atomic<uint64_t> trail_recorded{0},trail_rejected{0},trail_used{0},trail_heads{0},trail_head_moved{0},trail_no_old_head{0};
std::atomic<uint64_t> trail_shift_sum_mpx{0},trail_shift_max_mpx{0},trail_shift_n{0};
void trail_quad_emitted(CPUState* cpu,uint32_t) {
    if(!open || !writing || !(interp_swing_trail.load(std::memory_order_relaxed) || trail_capture_diag.load(std::memory_order_relaxed)))return;
    const uint32_t cmd=cpu->gpr[5]-0x1Cu;
    if(!ram(cmd,32,4)) {++trail_rejected;return;}
    TrailRecord r{};r.first=cmd&0xFFFFFFu;
    for(unsigned i=0;i<4;++i){r.words[i]=psx_mod_read_word(cmd+4+8*i);r.depth[i]=double(cpu->gte_data[16+i]&0xFFFFu);}
    // corner 3 was just projected (RTPS): its packet word must be SXY2
    if(r.words[3]!=cpu->gte_data[14] || !(r.depth[0]>0 && r.depth[1]>0 && r.depth[2]>0 && r.depth[3]>0)) {++trail_rejected;return;}
    const uint32_t head=psx_mod_read_word(0x800B8AB0u);
    r.head=head<12 && cpu->gpr[17]==0x800B8AB4u+20u*head;
    std::lock_guard<std::mutex> lock(billboard_mutex);
    TrailFrame& f=trail_frames[writing->serial&3];
    if(f.serial!=writing->serial){f.serial=writing->serial;f.records.clear();}
    if(f.records.size()<256){f.records.push_back(r);++trail_recorded;}
}
// The record of a frame's packet (address + four corner words), from the frame's or the previous serial's list.
bool trail_lookup(const Frame& f,const Packet& packet,TrailRecord& out) {
    if(packet.words!=8)return false;
    const uint32_t* w=f.commands.data()+packet.first;
    std::lock_guard<std::mutex> lock(billboard_mutex);
    for(uint64_t serial:{f.serial,f.serial-1}) {
        const TrailFrame& t=trail_frames[serial&3];
        if(t.serial!=serial)continue;
        for(const auto& r:t.records)
            if(r.first==(packet.address&0xFFFFFFu) && w[1]==r.words[0] && w[3]==r.words[1] && w[5]==r.words[2] && w[7]==r.words[3]) {out=r;return true;}
    }
    return false;
}
// Corners 0/1 (base, tip) of a frame's head quad, re-projected from that frame's camera into `to`.
bool trail_head_view(const Frame& f,const PsxPresentationCamera& cam,const double inv[9],const PsxPresentationCamera& to,double view[2][3]) {
    for(const Packet& packet:f.packets) {
        if(packet.ui)continue;
        const uint32_t* w=f.commands.data()+packet.first;
        if((w[0]>>24)!=0x3Au && (w[0]>>24)!=0x38u)continue;
        TrailRecord r;
        if(!trail_lookup(f,packet,r) || !r.head)continue;
        for(unsigned j=0;j<2;++j) {
            const uint32_t xy=w[1+2*j];
            const double x=((int32_t(xy&2047)^1024)-1024)+packet.fraction_x[j],y=((int32_t((xy>>16)&2047)^1024)-1024)+packet.fraction_y[j];
            if(!reproject_point(cam,inv,to,x,y,r.depth[j],view[j]))return false;
        }
        return true;
    }
    return false;
}
// Head corners at `alpha`: base linear, base->tip direction slerped (the blade swings about the hand).
void trail_head_mix(const double o[2][3],const double n[2][3],double a,double out[2][3]) {
    double d0[3],d1[3],l0=0,l1=0,dot=0;
    for(unsigned k=0;k<3;++k){out[0][k]=o[0][k]*(1-a)+n[0][k]*a;d0[k]=o[1][k]-o[0][k];d1[k]=n[1][k]-n[0][k];l0+=d0[k]*d0[k];l1+=d1[k]*d1[k];}
    l0=std::sqrt(l0);l1=std::sqrt(l1);
    if(!(l0>1e-9) || !(l1>1e-9)) {for(unsigned k=0;k<3;++k)out[1][k]=o[1][k]*(1-a)+n[1][k]*a;return;}
    for(unsigned k=0;k<3;++k){d0[k]/=l0;d1[k]/=l1;dot+=d0[k]*d1[k];}
    dot=std::max(-1.0,std::min(1.0,dot));
    const double th=std::acos(dot),len=l0*(1-a)+l1*a;double wa=1-a,wb=a;
    if(th>1e-4 && th<3.1) {const double sn=std::sin(th);wa=std::sin((1-a)*th)/sn;wb=std::sin(a*th)/sn;}
    double dir[3],dn=0;for(unsigned k=0;k<3;++k){dir[k]=wa*d0[k]+wb*d1[k];dn+=dir[k]*dir[k];}
    dn=std::sqrt(dn);if(!(dn>1e-9)){for(unsigned k=0;k<3;++k)out[1][k]=o[1][k]*(1-a)+n[1][k]*a;return;}
    for(unsigned k=0;k<3;++k)out[1][k]=out[0][k]+dir[k]/dn*len;
}
// PSX_X_INTERP_PUNCH_RIBBON (OFF by default; live key PSX_X_INTERP_PUNCH_RIBBON=0|1). The Magic Punch trail is a
// ribbon (0x8006F3D0): up to 16 world history points are projected every frame (RTPS; SZ3>>2 kept at scratch
// 0x1F80000C+4i), widened on screen by K/depth, and drawn as textured semi-transparent quads (corners 0/2 from point
// i, 1/3 from point i+1) by the loop at 0x8006F8AC. The quads carry no source and no PGXP depth, so in interpolated
// images they stayed at the newer frame's native screen position while the camera and Spike were interpolated.
// Hook 0x8006F960 (quad complete; a3 = packet+0x24, s2 = i, t3 = &depth[i], s7 = &edge[i]) records the corner
// depths so the quads are re-projected through the camera change (the billboard path). The ribbon's own history
// still advances once per tick (no new points are invented).
std::atomic<bool> interp_punch_ribbon{false};
std::atomic<uint64_t> ribbon_recorded{0},ribbon_rejected{0};
void punch_ribbon_emitted(CPUState* cpu,uint32_t) {
    if(!open || !writing || !interp_punch_ribbon.load(std::memory_order_relaxed))return;
    const uint32_t packet=cpu->gpr[7]-0x24u,dp=cpu->gpr[11],edge=cpu->gpr[23];
    if(!ram(packet,40,4) || (dp>>12)!=0x1F800u || (edge>>12)!=0x1F800u || psx_mod_read_word(edge)!=psx_mod_read_word(packet+8)){++ribbon_rejected;return;}
    const double d0=double(int32_t(psx_mod_read_word(dp)))*4,d1=double(int32_t(psx_mod_read_word(dp+4)))*4;
    if(!(d0>0 && d1>0 && d0<65536 && d1<65536)){++ribbon_rejected;return;}
    const double depth[4]={d0,d1,d0,d1};
    billboard_record(packet,depth);++ribbon_recorded;
}
// Per-corner depths of a recorded packet of frame `f`; false when none.
bool billboard_depth(const Frame& f,const Packet& packet,double depth[4]) {
    // The list drawn at a frame's DrawOTag was mostly built during the previous frame (double-buffered OT):
    // look in both, newest first; address + all four corner words must match.
    std::lock_guard<std::mutex> lock(billboard_mutex);
    const uint32_t* w=f.commands.data()+packet.first;
    if(packet.words!=9)return false;
    for(uint64_t serial:{f.serial,f.serial-1}) {
        const BillboardFrame& b=billboard_frames[serial&3];
        if(b.serial!=serial)continue;
        for(const auto& r:b.records)
            if(r.first==(packet.address&0xFFFFFFu) && w[1]==r.words[0] && w[3]==r.words[1] &&
                    w[5]==r.words[2] && w[7]==r.words[3]) {for(unsigned i=0;i<4;++i)depth[i]=r.depth[i];return true;}
    }
    return false;
}
// PSX_X_INTERP_SCREEN_LERP (OFF by default; live key PSX_X_INTERP_SCREEN_LERP=0|1). Effect primitives with no
// source and no depth (snow flakes, rain streaks = GP0 lines, splash and glow sprites, sparkles) cannot be
// re-projected, so every interpolated image drew them at the NEWER frame's native screen position: with
// PSX_X_VK_UNLOCKED_THREAD they stand still for 4-8 displayed frames and then jump, against a world that moves every
// frame (snow and rain step at 30 Hz, a glow halo trails Spike). With the switch ON each such primitive of the newer
// frame is matched to the same primitive of the older frame (same GP0 opcode, same texture page/CLUT/UV words, similar
// size; the nearest one within ScreenLerpRadius px, unambiguous, one-to-one) and drawn at the screen-space blend
// old + (new - old) * alpha. Unmatched primitives (new particles, ambiguous rain) stay native as before. HUD packets
// and large (> ScreenLerpMaxSize px) primitives are left alone.
std::atomic<bool> interp_screen_lerp{false};
std::atomic<uint64_t> slerp_pairs{0},slerp_candidates{0},slerp_matched{0},slerp_ambiguous{0},slerp_far{0},slerp_lines{0};
constexpr double ScreenLerpRadius=24,ScreenLerpMaxSize=160;
struct SlerpPrim {size_t k;unsigned op,n;double x[4],y[4];double cx,cy,w,h;uint64_t key;};
struct SlerpMatch {size_t k;unsigned n;double ox[4],oy[4];};
struct SlerpCache {uint64_t old_serial=0,new_serial=0;std::vector<SlerpMatch> matches;} slerp_cache;
// Unsourced, depth-less polygons and plain lines of `f`, in screen space (packet XY + draw offset - area origin).
void slerp_collect(const Frame& f,std::vector<SlerpPrim>& out) {
    GpuDrawingEnvironment env=f.environment;
    for(size_t k=0;k<f.packets.size();++k) {
        const Packet& packet=f.packets[k];const uint32_t* w=f.commands.data()+packet.first;const unsigned op=w[0]>>24;
        if(op==0xE3){env.area.left=w[0]&1023;env.area.top=(w[0]>>10)&511;continue;}
        if(op==0xE5){const int32_t a=int32_t(w[0]&0x7FF),b=int32_t((w[0]>>11)&0x7FF);env.area.offset_x=(a^1024)-1024;env.area.offset_y=(b^1024)-1024;continue;}
        if(packet.ui)continue;
        SlerpPrim pr{};pr.k=k;pr.op=op;
        const double ox=env.area.offset_x-double(env.area.left),oy=env.area.offset_y-double(env.area.top);
        uint64_t key=uint64_t(op)<<56;
        if((op&0xE0u)==0x20u) {
            const bool texture=(op&4)!=0,shaded=(op&16)!=0;const unsigned n=(op&8)?4:3,stride=1+unsigned(texture)+unsigned(shaded);
            if(packet.words!=n*stride+unsigned(!shaded))continue;
            bool unknown=true,depth=true;
            for(unsigned j=0;j<n;++j){if(packet.source[j] && !(packet.source[j]&ReprojectToken))unknown=false;if(!(packet.q[j]>0))depth=false;}
            if(!unknown || depth)continue;
            pr.n=n;
            for(unsigned j=0;j<n;++j) {
                const uint32_t xy=w[1+j*stride];
                pr.x[j]=((int32_t(xy&2047)^1024)-1024)+packet.fraction_x[j]+ox;pr.y[j]=((int32_t((xy>>16)&2047)^1024)-1024)+packet.fraction_y[j]+oy;
                if(texture)key=key*1000003u+(w[2+j*stride]&(j<2?0xFFFFFFFFu:0xFFFFu)); // UVs + CLUT (corner 0) + texpage (corner 1)
            }
        } else if((op&0xE8u)==0x40u && packet.words==((op&16u)?4u:3u)) {
            if(packet.source[0]&&!(packet.source[0]&ReprojectToken))continue;
            if(packet.source[1]&&!(packet.source[1]&ReprojectToken))continue;
            pr.n=2;
            for(unsigned j=0;j<2;++j) {
                const uint32_t xy=w[1+j*((op&16u)?2u:1u)];
                pr.x[j]=((int32_t(xy&2047)^1024)-1024)+ox;pr.y[j]=((int32_t((xy>>16)&2047)^1024)-1024)+oy;
            }
        } else continue;
        double x0=1e9,x1=-1e9,y0=1e9,y1=-1e9;
        for(unsigned j=0;j<pr.n;++j){x0=std::min(x0,pr.x[j]);x1=std::max(x1,pr.x[j]);y0=std::min(y0,pr.y[j]);y1=std::max(y1,pr.y[j]);}
        pr.w=x1-x0;pr.h=y1-y0;pr.cx=(x0+x1)*.5;pr.cy=(y0+y1)*.5;
        if(pr.w>ScreenLerpMaxSize || pr.h>ScreenLerpMaxSize)continue;
        pr.key=key;out.push_back(pr);
    }
}
void slerp_match(const Frame& old_frame,const Frame& new_frame,std::vector<SlerpMatch>& matches) {
    std::vector<SlerpPrim> a,b;slerp_collect(old_frame,a);slerp_collect(new_frame,b);
    slerp_candidates+=b.size();
    struct Cand {double d;size_t i,j;};std::vector<Cand> cands;
    std::vector<double> best(b.size(),1e30),second(b.size(),1e30);
    for(size_t j=0;j<b.size();++j)for(size_t i=0;i<a.size();++i) {
        if(a[i].key!=b[j].key || a[i].n!=b[j].n)continue;
        if(std::abs(a[i].w-b[j].w)>std::max(4.0,.5*b[j].w) || std::abs(a[i].h-b[j].h)>std::max(4.0,.5*b[j].h))continue;
        const double d=std::hypot(a[i].cx-b[j].cx,a[i].cy-b[j].cy);
        if(d<best[j]){second[j]=best[j];best[j]=d;}else if(d<second[j])second[j]=d;
        if(d<=ScreenLerpRadius)cands.push_back({d,i,j});
    }
    std::sort(cands.begin(),cands.end(),[](const Cand& x,const Cand& y){return x.d<y.d;});
    std::vector<char> used_a(a.size(),0),used_b(b.size(),0);
    for(const auto& c:cands) {
        if(used_a[c.i] || used_b[c.j])continue;
        // Ambiguous: a second candidate almost as near (dense rain/snow) -> keep native.
        if(c.d>2 && second[c.j]<1.5*c.d){++slerp_ambiguous;used_b[c.j]=1;continue;}
        used_a[c.i]=used_b[c.j]=1;
        SlerpMatch m{};m.k=b[c.j].k;m.n=b[c.j].n;
        // corners in the newer frame's packet space
        for(unsigned q=0;q<m.n;++q){m.ox[q]=a[c.i].x[q];m.oy[q]=a[c.i].y[q];}
        matches.push_back(m);++slerp_matched;if(m.n==2)++slerp_lines;
    }
    for(size_t j=0;j<b.size();++j)if(!used_b[j] && best[j]>ScreenLerpRadius && best[j]<1e29)++slerp_far;
    std::sort(matches.begin(),matches.end(),[](const SlerpMatch& x,const SlerpMatch& y){return x.k<y.k;}); // screen_lerp walks packets in order
}
void screen_lerp(const Frame& f,const FastPair& p,GeometrySamples& result) {
    if(!p.reproject_ok || !p.old_frame || p.new_frame!=&f)return;
    if(slerp_cache.old_serial!=p.old_frame->serial || slerp_cache.new_serial!=f.serial) {
        slerp_cache.old_serial=p.old_frame->serial;slerp_cache.new_serial=f.serial;slerp_cache.matches.clear();
        slerp_match(*p.old_frame,f,slerp_cache.matches);++slerp_pairs;
    }
    const auto& cam=result.camera;double inverse[9]={1,0,0,0,1,0,0,0,1};
    if(cam.flags && !inverse_linear(cam.view_linear,inverse))return;
    const double a=result.alpha;
    // the newer frame's screen->packet transform, per packet (offset/area tracked like slerp_collect)
    GpuDrawingEnvironment env=f.environment;size_t next=0;
    for(size_t k=0;k<f.packets.size() && next<slerp_cache.matches.size();++k) {
        const uint32_t* w=f.commands.data()+f.packets[k].first;const unsigned op=w[0]>>24;
        if(op==0xE3){env.area.left=w[0]&1023;env.area.top=(w[0]>>10)&511;continue;}
        if(op==0xE5){const int32_t aa=int32_t(w[0]&0x7FF),bb=int32_t((w[0]>>11)&0x7FF);env.area.offset_x=(aa^1024)-1024;env.area.offset_y=(bb^1024)-1024;continue;}
        const SlerpMatch& m=slerp_cache.matches[next];
        if(m.k!=k)continue;
        ++next;
        Packet& packet=const_cast<Packet&>(f.packets[k]);
        const double ox=env.area.offset_x-double(env.area.left),oy=env.area.offset_y-double(env.area.top);
        const bool shaded=(op&16)!=0,texture=(op&4)!=0;
        const unsigned stride=m.n==2?(shaded?2u:1u):1+unsigned(texture)+unsigned(shaded);
        PsxPresentationSample corner[4]{};bool ok=true;
        for(unsigned j=0;j<m.n && ok;++j) {
            const uint32_t xy=w[1+j*stride];
            const double nx=((int32_t(xy&2047)^1024)-1024)+(m.n==2?0:packet.fraction_x[j]),ny=((int32_t((xy>>16)&2047)^1024)-1024)+(m.n==2?0:packet.fraction_y[j]);
            const double x=(m.ox[j]-ox)+(nx-(m.ox[j]-ox))*a,y=(m.oy[j]-oy)+(ny-(m.oy[j]-oy))*a;
            constexpr double z=1024;
            if(m.n==2) {corner[j].view[0]=(x-cam.center_x)*z/cam.focal_x;corner[j].view[1]=(y-cam.center_y)*z/cam.focal_y;corner[j].view[2]=z;}
            else if(!reproject_point(cam,inverse,cam,x,y,z,corner[j].view))ok=false;
            corner[j].interpolated=1;
        }
        if(!ok)continue;
        for(unsigned j=0;j<m.n;++j) {
            const uint64_t token=ReprojectToken|(uint64_t(k)<<2)|j;
            packet.source[j]=token;(*result.vertices.map)[token]=corner[j];
        }
    }
    static uint64_t win_ms=0;const uint64_t now_ms=SDL_GetTicks();
    if(!win_ms)win_ms=now_ms;
    if(now_ms-win_ms>=5000) {
        std::fprintf(stderr,"[interp-slerp] t=%.1fs pairs=%llu candidates=%llu matched=%llu (lines %llu) ambiguous=%llu far=%llu%c",now_ms/1000.0,
            (unsigned long long)slerp_pairs.exchange(0),(unsigned long long)slerp_candidates.exchange(0),(unsigned long long)slerp_matched.exchange(0),
            (unsigned long long)slerp_lines.exchange(0),(unsigned long long)slerp_ambiguous.exchange(0),(unsigned long long)slerp_far.exchange(0),10);
        std::fflush(stderr);win_ms=now_ms;
    }
}
void reproject_unknown(const Frame& f,const FastPair& p,GeometrySamples& result) {
    if(!p.reproject_ok)return;
    uint64_t done=0,no_depth=0,failed=0,guarded=0;
    const bool mid=result.alpha>.4 && result.alpha<.6;uint64_t mid_packets=0,shift_sum=0,shift_max=0,over1=0;
    for(size_t k=0;k<f.packets.size();++k) {
        Packet& packet=const_cast<Packet&>(f.packets[k]); // only source[] is written, with tokens no capture makes
        if(packet.ui)continue;
        const uint32_t* w=f.commands.data()+packet.first;const unsigned op=w[0]>>24;
        if((op&0xE0u)!=0x20u)continue;
        const bool texture=(op&4)!=0,shaded=(op&16)!=0;
        const unsigned n=(op&8)?4:3,stride=1+unsigned(texture)+unsigned(shaded);
        if(packet.words!=n*stride+unsigned(!shaded))continue;
        bool unknown=true;
        for(unsigned j=0;j<n;++j)if(packet.source[j] && !(packet.source[j]&ReprojectToken))unknown=false;
        if(!unknown)continue;
        const bool all_depth=[&]{for(unsigned j=0;j<n;++j)if(!(packet.q[j]>0))return false;return true;}();
        bool billboard=false;double billboard_z[4]{};
        TrailRecord trail{};bool is_trail=false;
        if(interp_swing_trail.load(std::memory_order_relaxed) && n==4 && shaded && !texture && trail_lookup(f,packet,trail)) {
            is_trail=true;billboard=true;for(unsigned j=0;j<4;++j)billboard_z[j]=trail.depth[j];++trail_used;
        } else
        if((interp_billboard.load(std::memory_order_relaxed) || interp_gadget_fx.load(std::memory_order_relaxed) || interp_punch_ribbon.load(std::memory_order_relaxed)) && n==4 && texture && !shaded) {
            billboard=billboard_depth(f,packet,billboard_z);
            if(billboard)++bb_used;else if(!all_depth)++bb_missing;
        }
        if(!billboard && !interp_reproject.load(std::memory_order_relaxed))continue;
        PsxPresentationSample corner[4]{};bool ok=true;double shift=0;
        for(unsigned j=0;j<n && ok;++j) {
            if(!billboard && !(packet.q[j]>0)) {++no_depth;ok=false;break;}
            const uint32_t xy=w[1+j*stride];
            const double x=((int32_t(xy&2047)^1024)-1024)+packet.fraction_x[j];
            const double y=((int32_t((xy>>16)&2047)^1024)-1024)+packet.fraction_y[j];
            if(!reproject_point(p.new_camera,p.new_inverse,result.camera,x,y,billboard?billboard_z[j]:1.0/packet.q[j],corner[j].view)) {++failed;ok=false;break;}
            corner[j].interpolated=1;
            // Guard: a corner near/behind the camera plane or moved further than any half-frame camera step
            // plausibly moves a world point (depth error, clamped GTE depth) keeps the whole polygon native.
            const auto& c=result.camera;double v[3]={corner[j].view[0],corner[j].view[1],corner[j].view[2]};
            if(c.flags&PSX_PRESENTATION_CAMERA_VIEW_LINEAR)
                for(unsigned r=0;r<3;++r){v[r]=0;for(unsigned q=0;q<3;++q)v[r]+=c.view_linear[r*3+q]*corner[j].view[q];}
            const double moved=v[2]>0?std::hypot(c.center_x+c.focal_x*v[0]/v[2]-x,c.center_y+c.focal_y*v[1]/v[2]-y):1e9;
            if(!(v[2]>=std::max(1.0,c.near_z)) || !(moved<=ReprojectMaxShift)) {++guarded;ok=false;break;}
            shift=std::max(shift,moved);
        }
        if(!ok)continue;
        if(is_trail && trail.head) {
            ++trail_heads;
            double ov[2][3],mix[2][3];
            if(p.old_frame && trail_head_view(*p.old_frame,p.old_camera,p.old_inverse,result.camera,ov)) {
                const double nv[2][3]={{corner[0].view[0],corner[0].view[1],corner[0].view[2]},{corner[1].view[0],corner[1].view[1],corner[1].view[2]}};
                trail_head_mix(ov,nv,result.alpha,mix);
                const auto& c=result.camera;
                for(unsigned j=0;j<2;++j) {
                    if(!(mix[j][2]>std::max(1.0,c.near_z)))continue;
                    const double sx=c.focal_x*corner[j].view[0]/corner[j].view[2],sy=c.focal_y*corner[j].view[1]/corner[j].view[2];
                    const double mx=c.focal_x*mix[j][0]/mix[j][2],my=c.focal_y*mix[j][1]/mix[j][2];
                    const double d=std::hypot(mx-sx,my-sy);
                    if(result.alpha>.4 && result.alpha<.6){++trail_shift_n;trail_shift_sum_mpx+=uint64_t(d*1000);const uint64_t m=uint64_t(d*1000);for(uint64_t q=trail_shift_max_mpx.load();m>q && !trail_shift_max_mpx.compare_exchange_weak(q,m););}
                    for(unsigned k=0;k<3;++k)corner[j].view[k]=mix[j][k];
                }
                ++trail_head_moved;
            } else ++trail_no_old_head;
        }
        if(mid) {const uint64_t m=uint64_t(std::min(shift,1e6)*1000);++mid_packets;shift_sum+=m;shift_max=std::max(shift_max,m);if(shift>1)++over1;}
        for(unsigned j=0;j<n;++j) {
            const uint64_t token=ReprojectToken|(uint64_t(k)<<2)|j;
            packet.source[j]=token;(*result.vertices.map)[token]=corner[j];
        }
        ++done;
    }
    reproject_packets+=done;reproject_no_depth+=no_depth;reproject_fail+=failed;reproject_guarded+=guarded;
    reproject_mid_packets+=mid_packets;reproject_shift_sum_mpx+=shift_sum;reproject_shift_over1+=over1;
    for(uint64_t m=reproject_shift_max_mpx.load();shift_max>m && !reproject_shift_max_mpx.compare_exchange_weak(m,shift_max););
    static uint64_t win_ms=0;const uint64_t now_ms=SDL_GetTicks();
    if(!win_ms)win_ms=now_ms;
    if(now_ms-win_ms>=5000) {
        const uint64_t mp=reproject_mid_packets.exchange(0),sum=reproject_shift_sum_mpx.exchange(0);
        std::fprintf(stderr,"[interp-reproject] t=%.1fs packets=%llu no_depth=%llu failed=%llu guarded=%llu (5 s window, all alphas) | mid-frame shift px: packets=%llu mean=%.2f max=%.2f >1px=%llu%c",now_ms/1000.0,
            (unsigned long long)reproject_packets.exchange(0),(unsigned long long)reproject_no_depth.exchange(0),
            (unsigned long long)reproject_fail.exchange(0),(unsigned long long)reproject_guarded.exchange(0),(unsigned long long)mp,mp?sum/1000.0/mp:0.0,
            reproject_shift_max_mpx.exchange(0)/1000.0,(unsigned long long)reproject_shift_over1.exchange(0),10);
        if(interp_instance_key.load())
            std::fprintf(stderr,"[interp-instance] t=%.1fs frames=%llu batches_with_copy_index=%llu | track %s matched=%llu fresh=%llu renumbered=%llu%c",now_ms/1000.0,
                (unsigned long long)instance_frames.exchange(0),(unsigned long long)instance_batches.exchange(0),interp_instance_track.load()?"ON":"OFF",
                (unsigned long long)instance_track_matched.exchange(0),(unsigned long long)instance_track_fresh.exchange(0),(unsigned long long)instance_track_renumbered.exchange(0),10);
        if(interp_punch_ribbon.load())
            std::fprintf(stderr,"[interp-ribbon] t=%.1fs recorded=%llu rejected=%llu%c",now_ms/1000.0,
                (unsigned long long)ribbon_recorded.exchange(0),(unsigned long long)ribbon_rejected.exchange(0),10);
        if(interp_swing_trail.load()) {
            const uint64_t sn=trail_shift_n.exchange(0),ss=trail_shift_sum_mpx.exchange(0);
            std::fprintf(stderr,"[interp-trail] t=%.1fs recorded=%llu rejected=%llu used=%llu heads=%llu moved=%llu no_old_head=%llu | mid-frame head shift px: n=%llu mean=%.2f max=%.2f%c",now_ms/1000.0,
                (unsigned long long)trail_recorded.exchange(0),(unsigned long long)trail_rejected.exchange(0),(unsigned long long)trail_used.exchange(0),
                (unsigned long long)trail_heads.exchange(0),(unsigned long long)trail_head_moved.exchange(0),(unsigned long long)trail_no_old_head.exchange(0),
                (unsigned long long)sn,sn?ss/1000.0/sn:0.0,trail_shift_max_mpx.exchange(0)/1000.0,10);
        }
        if(interp_camera_ortho.load())
            std::fprintf(stderr,"[interp-camera] t=%.1fs ortho used=%llu refused=%llu (cumulative)%c",now_ms/1000.0,
                (unsigned long long)camera_ortho_used.load(),(unsigned long long)camera_ortho_refused.load(),10);
        if(interp_gadget_fx.load())
            std::fprintf(stderr,"[interp-tags] t=%.1fs gadget-fx recorded=%llu rejected=%llu%c",now_ms/1000.0,
                (unsigned long long)gfx_recorded.exchange(0),(unsigned long long)gfx_rejected.exchange(0),10);
        if(interp_billboard.load())
            std::fprintf(stderr,"[interp-tags] t=%.1fs billboard recorded=%llu rejected=%llu used=%llu missing=%llu | ring vertices=%llu packets=%llu rejected=%llu%c",now_ms/1000.0,
                (unsigned long long)bb_recorded.exchange(0),(unsigned long long)bb_rejected.exchange(0),(unsigned long long)bb_used.exchange(0),(unsigned long long)bb_missing.exchange(0),
                (unsigned long long)ring_vertices.exchange(0),(unsigned long long)ring_packets.exchange(0),(unsigned long long)ring_rejected.exchange(0),10);
        std::fflush(stderr);win_ms=now_ms;
    }
}
// PSX_X_INTERP_OVERLAY_NATIVE (OFF by default; live key PSX_X_INTERP_OVERLAY_NATIVE=0|1). A mod overlay drawn with
// direct GP0 writes at vblank (the Quick Gadget Select row, ape_quick_gadget_select_plugin.c) is not part of the
// game's display list, so the interpolated image has no row: with 60 FPS on it showed in every other presented
// frame (30 Hz flicker). With the switch ON, while such an overlay is on screen the pair is refused ("mod overlay
// drawn outside the display list") and the native frame is shown: the row is steady, the scene runs at 30 FPS
// only while the row is open. The plugin publishes its state through ape_interp_overlay_active (null when the
// plugin is not linked, e.g. in unit tests).
} // namespace (reopened below)
extern "C" { int (*ape_interp_overlay_active)(void)=nullptr; }
namespace {
std::atomic<bool> interp_overlay_native{false};
std::atomic<uint64_t> interp_overlay_refused{0};
uint64_t interp_fast_total[3]{}; // compares, builds, reuses since boot (the windows above reset)
// Entry point used by every caller. The fast path serves only the live pair (the published frames),
// read like prepare_display_sample reads them: on the GL owner, or by a debug command that holds
// GL ownership and published_mutex. Debug commands on copied frames take the original path.
// ---- PSX_X_INTERP_SHOT_HOLD (helper cutscene2, session 20261207-s5; OFF by default; live key) -------------
// Outside play a "shot" (same phase, no camera cut) could alternate between interpolated pairs and pairs that
// fall back to the native frame (opening: "unknown geometry failure" = nothing paired, display binding/pair
// gaps): the image flips between the high-res geometry render and the native frame several times per second.
// ON: in every phase except play (3/4/5), once a shot that has shown interpolated pairs shows a native pair (any
// refusal, or a pair the guards dropped before sampling), every later pair of that shot is native too, until the next shot boundary
// (phase change, camera cut, title reset). Optional recovery: PSX_X_INTERP_SHOT_HOLD_RECOVER=n (default 0 =
// never) re-enables interpolation after n consecutive good pairs (one switch, not flicker).
// The verdict is made once per pair (first sample, the emulation thread's midpoint) and reused for every
// other alpha of that pair (display-rate samples), so a pair is wholly interpolated or wholly native.
// [interp-shot] 5 s line (always counted, applied only when ON): per phase pairs, raw ok, shown, held, and
// "flips" = shown native<->interpolated changes inside a shot (not at a cut/phase change) = visible flicker.
extern "C" int psx_live_register(const char* key,int (*handler)(const char* value,char* msg,size_t msg_cap));
std::atomic<bool> interp_shot_hold{false};
std::atomic<uint32_t> interp_shot_recover{30};
std::atomic<uint64_t> sprite_guarded{0}; // PSX_X_INTERP_SPRITE_GUARD refusals (below)
struct ShotState {
    uint64_t epoch=0,last_serial=0;uint32_t last_phase=~0u;
    bool held=false,last_shown=false,have=false,last_cut=false,shown_in_shot=false;uint32_t ok_run=0,releases=0;
    uint64_t verdict_serial=0;bool verdict_shown=false;
};
ShotState shot_state;
struct ShotStats {uint32_t pairs=0,raw_ok=0,shown=0,held=0,flips=0,gaps=0,cuts=0;};
ShotStats shot_stats[64];
inline bool shot_play_phase(uint32_t phase) {return phase==3 || phase==4 || phase==5;}
// Pure decision (unit-tested): returns whether pair (old_serial -> new_serial) is shown interpolated.
// raw_ok = the pair sampled with something paired; cut = refused as a camera cut (shot boundary itself).
bool shot_decide(ShotState& st,bool hold_on,uint32_t recover,uint64_t epoch,uint64_t old_serial,uint64_t new_serial,
                 uint32_t old_phase,uint32_t new_phase,bool raw_ok,bool cut) {
    ShotStats& ss=shot_stats[new_phase&63];++ss.pairs;if(raw_ok)++ss.raw_ok;if(cut)++ss.cuts;
    const bool boundary=epoch!=st.epoch || old_phase!=new_phase || new_phase!=st.last_phase || cut;
    const bool gap=st.have && !boundary && st.last_serial!=old_serial; // pairs in between were native (early refusal)
    if(gap)++ss.gaps;
    if(boundary || shot_play_phase(new_phase)) {st.held=false;st.ok_run=0;}
    if(boundary) {st.shown_in_shot=false;st.releases=0;}
    // a native pair only holds the shot once it has shown interpolated pairs (a shot that starts native and then
    // turns interpolated switches once, at its start; no flicker)
    if((gap || (!raw_ok && !cut)) && !shot_play_phase(new_phase) && st.shown_in_shot) {st.held=true;st.ok_run=0;}
    // Release: a held shot turns interpolated again after more than `recover` consecutive good pairs (default 30 =
    // 1 s of 30 Hz game frames). Each further release in the same shot needs twice as many (30, 60, 120, 240 max),
    // so a shot that keeps failing settles native instead of alternating. Without a release, screens with no cut
    // (stage select browsing, results) stayed native for minutes after one refusal at their start (user log
    // 20261207_070442: ph7 87 s and ph8 held with every pair ok).
    if(raw_ok) {++st.ok_run;
        if(st.held && recover && st.ok_run>(recover<<std::min<uint32_t>(st.releases,3u))) {st.held=false;++st.releases;}}
    const bool shown=raw_ok && !(hold_on && st.held);
    if(!shown && raw_ok)++ss.held;
    if(shown) {++ss.shown;st.shown_in_shot=true;}
    // flicker: a change of the shown state inside a shot; a gap counts as native shown in between
    if(st.have && !boundary && !st.last_cut) { // the pair right after a cut starts the new shot
        if(gap) ss.flips+=(st.last_shown?1:0)+(shown?1:0);
        else if(shown!=st.last_shown) ++ss.flips;
    }
    st.epoch=epoch;st.last_serial=new_serial;st.last_phase=new_phase;st.last_shown=shown;st.have=true;st.last_cut=cut;
    return shown;
}
void shot_report() {
    static uint64_t win_ms=0;const uint64_t now_ms=SDL_GetTicks();
    if(!win_ms)win_ms=now_ms;
    if(now_ms-win_ms<5000)return;
    win_ms=now_ms;bool any=false;
    for(unsigned ph=0;ph<64;++ph) {
        ShotStats& ss=shot_stats[ph];if(!ss.pairs)continue;
        if(!any)std::fprintf(stderr,"[interp-shot] t=%.1fs hold=%s sprite_guarded=%llu",now_ms/1000.0,interp_shot_hold.load()?"ON":"OFF",(unsigned long long)sprite_guarded.exchange(0));
        any=true;
        std::fprintf(stderr," | ph%u pairs=%u ok=%u shown=%u held=%u gaps=%u cuts=%u flips=%u",ph,ss.pairs,ss.raw_ok,ss.shown,ss.held,ss.gaps,ss.cuts,ss.flips);
        ss=ShotStats{};
    }
    if(any) {std::fputc('\n',stderr);std::fflush(stderr);}
}
// Fraction of the frame's draw area that its own display list paints (coarse 24x15 grid of cell centres; polygons,
// rectangles, fills and in-list VRAM writes count). A frame that paints much less than its area relies on pixels
// left in the buffer from earlier frames or written outside the list (title screen sky every other frame, pause
// menu and doorway iris over the frozen image): the interpolated image (cleared, list redrawn) lacks them.
double frame_list_coverage(const Frame& f) {
    const GpuDrawArea& a0=f.environment.area;
    const int L=int(a0.left),T=int(a0.top),W=int(a0.right)-L+1,H=int(a0.bottom)-T+1;
    if(W<=0 || H<=0)return 1.0;
    constexpr int GX=24,GY=15;bool cell[GY][GX]{};
    int ox=a0.offset_x,oy=a0.offset_y;
    const auto cx=[&](int i){return L+(2*i+1)*W/(2*GX);};const auto cy=[&](int j){return T+(2*j+1)*H/(2*GY);};
    const auto mark_rect=[&](int x0,int y0,int x1,int y1) { // absolute, inclusive-exclusive
        for(int j=0;j<GY;++j){const int y=cy(j);if(y<y0||y>=y1)continue;for(int i=0;i<GX;++i){const int x=cx(i);if(x>=x0&&x<x1)cell[j][i]=true;}}};
    const auto mark_tri=[&](const int* x,const int* y) {
        const double area=double(x[1]-x[0])*(y[2]-y[0])-double(x[2]-x[0])*(y[1]-y[0]);
        if(area==0)return;
        const int minx=std::min({x[0],x[1],x[2]}),maxx=std::max({x[0],x[1],x[2]}),miny=std::min({y[0],y[1],y[2]}),maxy=std::max({y[0],y[1],y[2]});
        for(int j=0;j<GY;++j){const int py=cy(j);if(py<miny||py>maxy)continue;
            for(int i=0;i<GX;++i){const int px=cx(i);if(px<minx||px>maxx||cell[j][i])continue;
                double e[3];for(int k=0;k<3;++k){const int k1=(k+1)%3;e[k]=double(x[k1]-x[k])*(py-y[k])-double(y[k1]-y[k])*(px-x[k]);}
                if((e[0]>=0&&e[1]>=0&&e[2]>=0)||(e[0]<=0&&e[1]<=0&&e[2]<=0))cell[j][i]=true;}}};
    for(const Packet& p:f.packets) {
        const uint32_t* w=f.commands.data()+p.first;const unsigned op=w[0]>>24;
        if(op==0xE5){ox=(int(w[0]&2047)^1024)-1024;oy=(int((w[0]>>11)&2047)^1024)-1024;continue;}
        if(op==0x02 && p.words>=3){const int x=int(w[1]&0x3F0),y=int((w[1]>>16)&0x1FF),ww=int(((w[2]&0x3FF)+15)&~15),hh=int((w[2]>>16)&0x1FF);
            mark_rect(x,y,x+ww,y+hh);continue;}
        if((op==0x80 || op==0xA0) && p.words>=3){const unsigned d=op==0x80?2:1,s=op==0x80?3:2;if(p.words<=s)continue;
            const int x=int(w[d]&1023),y=int((w[d]>>16)&511),ww=int(w[s]&0xFFFF),hh=int(w[s]>>16);mark_rect(x,y,x+ww,y+hh);continue;}
        if((op&0xE0u)==0x20u){const unsigned n=(op&8)?4:3,stride=1+((op&4)?1u:0u)+((op&16)?1u:0u);
            if(p.words<1+(n-1)*stride+1)continue;
            int x[4],y[4];for(unsigned i=0;i<n;++i){const uint32_t xy=w[1+i*stride];x[i]=((int(xy&2047)^1024)-1024)+ox;y[i]=((int((xy>>16)&2047)^1024)-1024)+oy;}
            mark_tri(x,y);if(n==4){const int x2[3]={x[1],x[2],x[3]},y2[3]={y[1],y[2],y[3]};mark_tri(x2,y2);}continue;}
        if((op&0xE0u)==0x60u){const bool tex=(op&4)!=0;const unsigned size=(op>>3)&3;const unsigned fixed[4]={0,1,8,16};
            if(p.words<2)continue;const uint32_t wh=size?0:(p.words>(tex?3u:2u)?w[tex?3:2]:0);
            const int ww=size?int(fixed[size]):int(tex?(wh&1023):std::min(wh&65535u,1023u)),hh=size?int(fixed[size]):int(tex?((wh>>16)&511):std::min(wh>>16,511u));
            const int x=((int(w[1]&2047)^1024)-1024)+ox,y=((int((w[1]>>16)&2047)^1024)-1024)+oy;mark_rect(x,y,x+ww,y+hh);continue;}
    }
    int n=0;for(auto& r:cell)for(bool c:r)n+=c;
    return double(n)/double(GX*GY);
}
// diag: textured primitives of f whose texture page overlaps the given VRAM rectangle (a frame buffer).
unsigned frame_fb_textures(const Frame& f,const GpuDrawArea& fb) {
    unsigned n=0;uint32_t mode=f.environment.mode;
    for(const Packet& p:f.packets) {
        const uint32_t* w=f.commands.data()+p.first;const unsigned op=w[0]>>24;
        if(op==0xE1){mode=w[0];continue;}
        unsigned page=~0u;
        if((op&0xE0u)==0x20u && (op&4)){const unsigned stride=1+1u+((op&16)?1u:0u);if(p.words>2+stride)page=w[2+stride]>>16;}
        else if((op&0xE0u)==0x60u && (op&4))page=mode&511;
        if(page==~0u)continue;
        const int px=int(page&15)*64,py=int((page>>4)&1)*256;
        if(px<int(fb.right)+1 && px+256>int(fb.left) && py<int(fb.bottom)+1 && py+256>int(fb.top))++n;
    }
    return n;
}
// PSX_X_INTERP_SPRITE_GUARD (helper cutscene2; OFF by default; live key): outside play, a pair whose newer frame
// draws a large textured sprite (GP0 0x64-0x67, >= 256x64) that starts above its draw area is refused. Measured on
// the title screen (LOAD GAME / NEW GAME): the sky strip is such a sprite (384x128 at y=-115, 13 rows visible);
// the interpolated image showed it only for the frames drawn into the lower buffer (area 0,256) and black for the
// upper one (area 0,0), so the sky flashed black/blue at 15 Hz (dump t_crop: top rows mean 0 vs 157 by crop_y).
// Root cause in the geometry path not found; with SHOT_HOLD the whole title screen then stays native (clean).
std::atomic<bool> interp_sprite_guard{false};
bool frame_offtop_sprite(const Frame& f) {
    GpuDrawArea area=f.environment.area;int oy=area.offset_y;
    for(const Packet& p:f.packets) {
        const uint32_t* w=f.commands.data()+p.first;const unsigned op=w[0]>>24;
        if(op==0xE3){area.top=(w[0]>>10)&511;continue;}
        if(op==0xE5){oy=(int((w[0]>>11)&2047)^1024)-1024;continue;}
        if((op&0xFCu)!=0x64u || p.words<4)continue;          // textured variable-size rectangle
        const unsigned width=w[3]&1023,height=(w[3]>>16)&511;
        const int y=((int((w[1]>>16)&2047)^1024)-1024)+oy;
        if(width>=256 && height>=64 && y<int(area.top))return true;
    }
    return false;
}
bool geometry_samples_unheld(const Frame& old_frame,const Frame& new_frame,double alpha,GeometrySamples& result);
bool geometry_samples(const Frame& old_frame,const Frame& new_frame,double alpha,GeometrySamples& result) {
    // A pair already judged held is refused without building its geometry again (the UT sampler asks for every
    // sample of the pair; measured S cpu 1288 vs 312 Mcyc/s in the held fly-in window before this).
    if(interp_shot_hold.load(std::memory_order_relaxed) && &new_frame==published.get() && &old_frame==previous_gpu_frame.get() &&
        shot_state.verdict_serial==new_frame.serial+1 && shot_state.epoch==new_frame.epoch && shot_state.held && !shot_state.verdict_shown) {
        result.paired=0;result.error="shot held native";return false;
    }
    bool ok=geometry_samples_unheld(old_frame,new_frame,alpha,result);
    // Only the live pair carries shot state (debug commands on copied frames are not judged).
    if(&new_frame!=published.get() || &old_frame!=previous_gpu_frame.get())return ok;
    if(ok && interp_sprite_guard.load(std::memory_order_relaxed) && !shot_play_phase(new_frame.phase) && frame_offtop_sprite(new_frame)) {
        ++sprite_guarded;result.error="large sprite above the draw area";result.paired=0;ok=false;
    }
    ShotState& st=shot_state;
    if(st.verdict_serial!=new_frame.serial+1 || st.epoch!=new_frame.epoch) {
        shot_report();
        const bool raw_ok=ok && result.paired;
        const bool cut=!ok && result.error && (!std::strcmp(result.error,"scene camera cut") || !std::strcmp(result.error,"camera cut"));
        st.verdict_shown=shot_decide(st,interp_shot_hold.load(std::memory_order_relaxed),interp_shot_recover.load(std::memory_order_relaxed),
            new_frame.epoch,old_frame.serial,new_frame.serial,old_frame.phase,new_frame.phase,raw_ok,cut);
        st.verdict_serial=new_frame.serial+1;
        static const bool shot_diag=[]{const char* d=std::getenv("PSX_X_INTERP_SHOT_DIAG");return d && *d=='1';}();
        if(shot_diag)std::fprintf(stderr,"[shot] t=%.3fs s=%llu ph=%u/%u cov=%.3f area=%u,%u fbtex=%u/%u pk=%zu ok=%d paired=%u shown=%d held=%d err=%s\n",SDL_GetTicks()/1000.0,
            (unsigned long long)new_frame.serial,old_frame.phase,new_frame.phase,frame_list_coverage(new_frame),new_frame.environment.area.left,new_frame.environment.area.top,
            frame_fb_textures(new_frame,old_frame.environment.area),frame_fb_textures(new_frame,new_frame.environment.area),new_frame.packets.size(),int(ok),result.paired,int(st.verdict_shown),int(st.held),ok?"-":result.error);
        static const char* shot_dump=std::getenv("PSX_X_INTERP_SHOT_DUMP"); // diag: dir; dumps the frame lists once at SHOT_DUMP_AT s
        static const double shot_dump_at=[]{const char* d=std::getenv("PSX_X_INTERP_SHOT_DUMP_AT");return d?std::atof(d):0.0;}();
        static int shot_dumped=0;
        if(shot_dump && shot_dumped<4 && SDL_GetTicks()/1000.0>=shot_dump_at) {
            char path[512];std::snprintf(path,sizeof path,"%s/list_%llu.txt",shot_dump,(unsigned long long)new_frame.serial);
            if(FILE* o=std::fopen(path,"w")) {
                const auto& ar=new_frame.environment.area;
                std::fprintf(o,"serial %llu area %u,%u-%u,%u off %d,%d mode %08x packets %zu\n",(unsigned long long)new_frame.serial,ar.left,ar.top,ar.right,ar.bottom,ar.offset_x,ar.offset_y,new_frame.environment.mode,new_frame.packets.size());
                for(const Packet& pk:new_frame.packets) {
                    const uint32_t* w=new_frame.commands.data()+pk.first;
                    std::fprintf(o,"%08x ui=%d src=%d:",pk.address,int(pk.ui),int(pk.source[0]!=0));
                    for(unsigned i=0;i<pk.words && i<13;++i)std::fprintf(o," %08x",w[i]);
                    std::fputc('\n',o);
                }
                std::fclose(o);
            }
            ++shot_dumped;
        }
        if(shot_diag && !result.paired) {
            // why nothing paired: key components that differ between the frames
            std::unordered_set<uint64_t> lo,ln,dlo,dln;unsigned zo=0,zn=0;
            for(const auto& b:old_frame.batches) {lo.insert(b.lifetime);dlo.insert(uint64_t(b.descriptor)<<32|b.asset);zo+=!b.lifetime;}
            for(const auto& b:new_frame.batches) {ln.insert(b.lifetime);dln.insert(uint64_t(b.descriptor)<<32|b.asset);zn+=!b.lifetime;}
            unsigned lc=0,dc=0;for(auto x:ln)lc+=lo.count(x);for(auto& x:dln)dc+=dlo.count(x);
            std::fprintf(stderr,"[shot-key] s=%llu batches %zu/%zu lifetimes %zu/%zu common %u zero %u/%u desc %zu/%zu common %u constructions=%llu\n",
                (unsigned long long)new_frame.serial,old_frame.batches.size(),new_frame.batches.size(),lo.size(),ln.size(),lc,zo,zn,
                dlo.size(),dln.size(),dc,(unsigned long long)constructions.load());
            const auto& oc=fast_pair.old_camera;const auto& nc=fast_pair.new_camera;
            std::fprintf(stderr,"[shot-cam] s=%llu focal %.4f/%.4f -> %.4f/%.4f center %.3f/%.3f -> %.3f/%.3f near %.3f -> %.3f\n",
                (unsigned long long)new_frame.serial,oc.focal_x,oc.focal_y,nc.focal_x,nc.focal_y,oc.center_x,oc.center_y,nc.center_x,nc.center_y,oc.near_z,nc.near_z);
        }
    }
    if(ok && result.paired && !st.verdict_shown) {result.error="shot held native";return false;}
    return ok;
}
// PSX_X_INTERP_ZOOM (helper cutscene2; OFF by default; live key): the framework refused every pair whose camera
// projection changed at all ("projection changes are discontinuities"). The opening's first shot zooms slowly
// (focal +0.75 every 2-3 frames: 259.50 -> 260.25 -> 261.00 ...), so every 2nd-3rd pair had nothing paired
// ("unknown geometry failure") and the image flipped between interpolated and native ~12 times a second. ON:
// a small projection change (focal <= 10 %, centre <= 4 px, near <= 10 %) is blended (presentation_scene.c);
// measured: slow zoom 0.3 %/pair, the opening's fast zoom-out at ~71 s 3.4 %/pair.
struct ZoomInit {ZoomInit() {
    const char* v=std::getenv("PSX_X_INTERP_ZOOM");psx_presentation_scene_set_zoom(v && *v && std::strcmp(v,"0")!=0);
    std::fprintf(stderr,"[interp] PSX_X_INTERP_ZOOM %s (small camera zoom/projection changes blended instead of a native pair; live key PSX_X_INTERP_ZOOM=0|1)\n",
        psx_presentation_scene_zoom()?"ON":"OFF");
    std::fflush(stderr);
    psx_live_register("PSX_X_INTERP_ZOOM",[](const char* value,char* msg,size_t cap)->int {
        if(!value || (std::strcmp(value,"0") && std::strcmp(value,"1")))return -1;
        const int was=psx_presentation_scene_zoom();psx_presentation_scene_set_zoom(value[0]=='1');
        std::snprintf(msg,cap,"camera zoom blend %s (was %s)",value[0]=='1'?"ON":"OFF",was?"ON":"OFF");return 0;});
}} zoom_init;
struct SpriteGuardInit {SpriteGuardInit() {
    const char* v=std::getenv("PSX_X_INTERP_SPRITE_GUARD");interp_sprite_guard=v && *v && std::strcmp(v,"0")!=0;
    std::fprintf(stderr,"[interp] PSX_X_INTERP_SPRITE_GUARD %s (outside play a frame with a large sprite starting above its draw area is shown native; live key PSX_X_INTERP_SPRITE_GUARD=0|1)%c",
        interp_sprite_guard.load()?"ON":"OFF",10);
    std::fflush(stderr);
    psx_live_register("PSX_X_INTERP_SPRITE_GUARD",[](const char* value,char* msg,size_t cap)->int {
        if(!value || (std::strcmp(value,"0") && std::strcmp(value,"1")))return -1;
        const bool on=value[0]=='1',was=interp_sprite_guard.exchange(on);
        std::snprintf(msg,cap,"large off-top sprite guard %s (was %s)",on?"ON":"OFF",was?"ON":"OFF");return 0;});
}} sprite_guard_init;
struct ShotHoldInit {ShotHoldInit() {
    const char* v=std::getenv("PSX_X_INTERP_SHOT_HOLD");interp_shot_hold=v && *v && std::strcmp(v,"0")!=0;
    const char* r=std::getenv("PSX_X_INTERP_SHOT_HOLD_RECOVER");interp_shot_recover=r && *r ? uint32_t(std::max(0,std::atoi(r))) : 30u;
    std::fprintf(stderr,"[interp] PSX_X_INTERP_SHOT_HOLD %s (outside play a shot with a native pair stays native until the next cut/phase change or until %u good pairs in a row, doubling per release in the shot, 0 = never; PSX_X_INTERP_SHOT_HOLD_RECOVER=n; live key PSX_X_INTERP_SHOT_HOLD=0|1)\n",
        interp_shot_hold.load()?"ON":"OFF",interp_shot_recover.load());
    std::fflush(stderr);
    psx_live_register("PSX_X_INTERP_SHOT_HOLD",[](const char* value,char* msg,size_t cap)->int {
        if(!value || (std::strcmp(value,"0") && std::strcmp(value,"1")))return -1;
        const bool on=value[0]=='1',was=interp_shot_hold.exchange(on);
        std::snprintf(msg,cap,"shot hold %s (was %s)",on?"ON":"OFF",was?"ON":"OFF");return 0;});
}} shot_hold_init;
void gadget_diag(const Frame& old_frame,const Frame& new_frame,const GeometrySamples& result,bool ok); // diag, end of file
bool geometry_samples_unheld(const Frame& old_frame,const Frame& new_frame,double alpha,GeometrySamples& result) {
    report_split();
    const int mode=interp_fast_mode.load();
    const bool live_pair=mode && &new_frame==published.get() && &old_frame==previous_gpu_frame.get();
    if(interp_overlay_native.load(std::memory_order_relaxed) && !interp_overlay_prims.load(std::memory_order_relaxed) && ape_interp_overlay_active && ape_interp_overlay_active()) {
        ++interp_overlay_refused;result.vertices.map->clear();result.error="mod overlay drawn outside the display list";return false;
    }
    if(!live_pair)return geometry_samples_original(old_frame,new_frame,alpha,result);
    const uint64_t builds=interp_fast_builds.load(),reuses=interp_fast_reuses.load();
    const GeometrySamples* fast=nullptr;
    const bool ok=fast_geometry_samples(old_frame,new_frame,alpha,fast);
    interp_fast_total[1]+=interp_fast_builds.load()-builds;interp_fast_total[2]+=interp_fast_reuses.load()-reuses;
    if(mode==2) {
        GeometrySamples original;
        const bool original_ok=geometry_samples_original(old_frame,new_frame,alpha,original);
        ++interp_fast_compares;++interp_fast_total[0];
        if(const char* what=fast_compare(ok,*fast,original_ok,original))
            if(++interp_fast_mismatches<=8) {
                std::fprintf(stderr,"[interp-fast] mismatch (%s) source %llu/%llu alpha=%.4f fast=%d/%s original=%d/%s\n",what,
                    (unsigned long long)old_frame.serial,(unsigned long long)new_frame.serial,alpha,int(ok),fast->error,
                    int(original_ok),original.error);
                std::fflush(stderr);
            }
    }
    result=*fast; // shares the pair's vertex table (valid until the next sample of any pair)
    if(ok && interp_screen_lerp.load(std::memory_order_relaxed))screen_lerp(new_frame,fast_pair,result); // before: re-projection wins
    if(ok && (interp_reproject.load(std::memory_order_relaxed) || interp_billboard.load(std::memory_order_relaxed) || interp_gadget_fx.load(std::memory_order_relaxed) || interp_swing_trail.load(std::memory_order_relaxed) || interp_punch_ribbon.load(std::memory_order_relaxed)))reproject_unknown(new_frame,fast_pair,result);
    gadget_diag(old_frame,new_frame,result,ok);
    return ok;
}
extern "C" int psx_live_register(const char* key,int (*handler)(const char* value,char* msg,size_t msg_cap));
int interp_fast_live(const char* value,char* msg,size_t cap) {
    const int mode=interp_fast_parse(value);if(mode<0)return -1;
    const int was=interp_fast_mode.exchange(mode);
    std::snprintf(msg,cap,"interpolation fast path %s (was %s)",interp_fast_name(mode),interp_fast_name(was));return 0;
}
// Boot line + live key (static initialisation of this translation unit).
struct InterpFastInit {
    InterpFastInit() {
        const char* value=std::getenv("PSX_X_INTERP_FAST");int mode=interp_fast_parse(value);
        if(mode<0) {std::fprintf(stderr,"[interp-fast] PSX_X_INTERP_FAST='%s' not understood (0|1|verify)\n",value);mode=0;}
        interp_fast_mode=mode;
        std::fprintf(stderr,"[interp-fast] PSX_X_INTERP_FAST %s (live key PSX_X_INTERP_FAST=0|1|verify)\n",interp_fast_name(mode));
        std::fflush(stderr);
        psx_live_register("PSX_X_INTERP_FAST",interp_fast_live);
    }
} interp_fast_init;
int interp_reproject_live(const char* value,char* msg,size_t cap) {
    if(!value || (std::strcmp(value,"0") && std::strcmp(value,"1")))return -1;
    const bool on=value[0]=='1',was=interp_reproject.exchange(on);
    std::snprintf(msg,cap,"re-project unsourced polygons through the camera change %s (was %s)",on?"ON":"OFF",was?"ON":"OFF");return 0;
}
struct InterpReprojectInit {
    InterpReprojectInit() {
        const char* value=std::getenv("PSX_X_INTERP_REPROJECT");
        interp_reproject=value && *value && std::strcmp(value,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_REPROJECT %s (unsourced 3D polygons follow the interpolated camera; live key PSX_X_INTERP_REPROJECT=0|1)\n",
            interp_reproject.load()?"ON":"OFF");
        std::fflush(stderr);
        psx_live_register("PSX_X_INTERP_REPROJECT",interp_reproject_live);
    }
} interp_reproject_init;
int interp_flag_live(std::atomic<bool>& flag,const char* what,const char* value,char* msg,size_t cap) {
    if(!value || (std::strcmp(value,"0") && std::strcmp(value,"1")))return -1;
    const bool on=value[0]=='1',was=flag.exchange(on);
    std::snprintf(msg,cap,"%s %s (was %s)",what,on?"ON":"OFF",was?"ON":"OFF");return 0;
}
int interp_billboard_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_billboard,"billboard re-projection",v,m,c);}
int interp_gadget_fx_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_gadget_fx,"gadget effect sprite re-projection",v,m,c);}
int interp_instance_key_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_instance_key,"multi-copy model instance keys",v,m,c);}
int interp_instance_track_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_instance_track,"multi-copy instance numbers tracked across frames",v,m,c);}
int interp_punch_ribbon_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_punch_ribbon,"Magic Punch ribbon re-projection",v,m,c);}
int interp_swing_trail_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_swing_trail,"Stun Club swing trail head interpolation",v,m,c);}
int interp_polylines_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_polylines,"polylines as native segments",v,m,c);}
struct InterpTagsInit {
    InterpTagsInit() {
        const char* b=std::getenv("PSX_X_INTERP_BILLBOARD");interp_billboard=b && *b && std::strcmp(b,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_BILLBOARD %s (screen-space water rings re-projected at their centre depth; live key PSX_X_INTERP_BILLBOARD=0|1)%c",interp_billboard.load()?"ON":"OFF",10);
        std::fflush(stderr);
        psx_live_register("PSX_X_INTERP_BILLBOARD",interp_billboard_live);
        const char* gfx=std::getenv("PSX_X_INTERP_GADGET_FX");interp_gadget_fx=gfx && *gfx && std::strcmp(gfx,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_GADGET_FX %s (hoop sparkles + sling reticle re-projected at their centre depth; live key PSX_X_INTERP_GADGET_FX=0|1)%c",interp_gadget_fx.load()?"ON":"OFF",10);
        psx_live_register("PSX_X_INTERP_GADGET_FX",interp_gadget_fx_live);
        const char* st=std::getenv("PSX_X_INTERP_SWING_TRAIL");interp_swing_trail=st && *st && std::strcmp(st,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_SWING_TRAIL %s (Stun Club swing trail re-projected, its head follows the interpolated blade; live key PSX_X_INTERP_SWING_TRAIL=0|1)%c",interp_swing_trail.load()?"ON":"OFF",10);
        psx_live_register("PSX_X_INTERP_SWING_TRAIL",interp_swing_trail_live);
        const char* pr=std::getenv("PSX_X_INTERP_PUNCH_RIBBON");interp_punch_ribbon=pr && *pr && std::strcmp(pr,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_PUNCH_RIBBON %s (Magic Punch ribbon quads re-projected at their point depths; live key PSX_X_INTERP_PUNCH_RIBBON=0|1)%c",interp_punch_ribbon.load()?"ON":"OFF",10);
        psx_live_register("PSX_X_INTERP_PUNCH_RIBBON",interp_punch_ribbon_live);
        const char* ik=std::getenv("PSX_X_INTERP_INSTANCE_KEY");interp_instance_key=ik && *ik && std::strcmp(ik,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_INSTANCE_KEY %s (models drawn several times per frame from one record get per-copy vertex keys; live key PSX_X_INTERP_INSTANCE_KEY=0|1)%c",interp_instance_key.load()?"ON":"OFF",10);
        psx_live_register("PSX_X_INTERP_INSTANCE_KEY",interp_instance_key_live);
        const char* it=std::getenv("PSX_X_INTERP_INSTANCE_TRACK");interp_instance_track=it && *it && std::strcmp(it,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_INSTANCE_TRACK %s (copies of a multi-copy record, e.g. the gold coins, keep their instance number across frames by world position; needs INSTANCE_KEY; live key PSX_X_INTERP_INSTANCE_TRACK=0|1)%c",interp_instance_track.load()?"ON":"OFF",10);
        psx_live_register("PSX_X_INTERP_INSTANCE_TRACK",interp_instance_track_live);
        const char* c=std::getenv("PSX_X_INTERP_POLYLINES");interp_polylines=c && *c && std::strcmp(c,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_POLYLINES %s (GP0 polylines drawn as native segments instead of failing the image; live key PSX_X_INTERP_POLYLINES=0|1)%c",interp_polylines.load()?"ON":"OFF",10);
        std::fflush(stderr);
        psx_live_register("PSX_X_INTERP_POLYLINES",interp_polylines_live);
    }
} interp_tags_init;
// PSX_X_INTERP_OVERLAY_PRIMS (OFF by default; live key PSX_X_INTERP_OVERLAY_PRIMS=0|1). The Quick Gadget Select row
// is drawn with direct GP0 writes at VBlank, outside the display list. With the switch ON the row's latest GP0 words
// (published by the plugin each VBlank, rectangles + E1/E2 only) are appended at the end of each captured frame as
// packets without sources, so the interpolated image draws the row too, at its native position, on top: the
// row stops flickering and the scene stays at 60 FPS. Takes precedence over PSX_X_INTERP_OVERLAY_NATIVE.
} // namespace (reopened below)
extern "C" { const uint32_t* ape_overlay_gp0_words_ptr=nullptr; const unsigned* ape_overlay_gp0_count_ptr=nullptr; } // set by the plugin
namespace {
std::atomic<uint64_t> overlay_frames{0},overlay_packets{0},overlay_rejected{0};
void append_overlay_packets(Frame& frame) {
    if(!interp_overlay_prims.load(std::memory_order_relaxed))return;
    if(!ape_overlay_gp0_words_ptr || !ape_overlay_gp0_count_ptr)return;
    const unsigned count=std::min(*ape_overlay_gp0_count_ptr,256u);
    if(!count)return;
    const uint32_t* w=ape_overlay_gp0_words_ptr;
    // Validate the whole list first: only E1/E2 and rectangles, complete.
    for(unsigned offset=0;offset<count;) {
        const unsigned op=w[offset]>>24;const int length=gpu_gp0_command_word_count(uint8_t(op));
        if(length<=0 || unsigned(length)>count-offset || !(op==0xE1 || op==0xE2 || (op&0xE0u)==0x60u)) {++overlay_rejected;return;}
        offset+=unsigned(length);
    }
    if(frame.commands.size()+count>MaxWords || frame.packets.size()+count>MaxNodes) {++overlay_rejected;return;}
    for(unsigned offset=0;offset<count;) {
        const unsigned op=w[offset]>>24;const unsigned length=unsigned(gpu_gp0_command_word_count(uint8_t(op)));
        Packet p{};p.address=0;p.first=uint32_t(frame.commands.size());p.words=length;
        for(unsigned i=0;i<length;++i)frame.commands.push_back(w[offset+i]);
        frame.packets.push_back(p);++overlay_packets;offset+=length;
    }
    ++overlay_frames;
}
int interp_overlay_prims_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_overlay_prims,"overlay rows drawn in interpolated images",v,m,c);}
struct InterpOverlayPrimsInit {
    InterpOverlayPrimsInit() {
        const char* a=std::getenv("PSX_X_INTERP_OVERLAY_PRIMS");interp_overlay_prims=a && *a && std::strcmp(a,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_OVERLAY_PRIMS %s (Quick Gadget Select row drawn in interpolated images; live key PSX_X_INTERP_OVERLAY_PRIMS=0|1)%c",interp_overlay_prims.load()?"ON":"OFF",10);
        std::fflush(stderr);
        psx_live_register("PSX_X_INTERP_OVERLAY_PRIMS",interp_overlay_prims_live);
    }
} interp_overlay_prims_init;
int interp_overlay_live(const char* value,char* msg,size_t cap) {
    if(!value || (std::strcmp(value,"0") && std::strcmp(value,"1")))return -1;
    const bool on=value[0]=='1',was=interp_overlay_native.exchange(on);
    std::snprintf(msg,cap,"native frames while a vblank mod overlay is shown %s (was %s)",on?"ON":"OFF",was?"ON":"OFF");return 0;
}
struct InterpOverlayInit {
    InterpOverlayInit() {
        const char* value=std::getenv("PSX_X_INTERP_OVERLAY_NATIVE");
        interp_overlay_native=value && *value && std::strcmp(value,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_OVERLAY_NATIVE %s (native frames while the Quick Gadget Select row is open; live key PSX_X_INTERP_OVERLAY_NATIVE=0|1)%c",
            interp_overlay_native.load()?"ON":"OFF",10);
        std::fflush(stderr);
        psx_live_register("PSX_X_INTERP_OVERLAY_NATIVE",interp_overlay_live);
    }
} interp_overlay_init;
} // namespace (reopened below)
// Test accessor: PSX_X_INTERP_REPROJECT round trip. A native corner re-projected into the same camera must land on
// the same screen point; into a camera turned/moved, it must equal the explicit world transform. Returns the worst
// screen error in pixels (or -1 when a step refused).
extern "C" double ape_presentation_reproject_selftest() {
    PsxPresentationCamera a{};a.focal_x=320;a.focal_y=300;a.center_x=192;a.center_y=120;a.near_z=16;
    a.pose.rotation[0]=std::cos(.2);a.pose.rotation[2]=std::sin(.2);for(double& v:a.pose.scale)v=1;
    a.pose.position[0]=100;a.pose.position[1]=-50;a.pose.position[2]=2000;
    double worst=0;
    for(int linear=0;linear<2;++linear) {
        PsxPresentationCamera c=a;double inverse[9]={1,0,0,0,1,0,0,0,1};
        if(linear) {const double m[9]={1.25,0,0,0,1,.05,0,0,1};std::memcpy(c.view_linear,m,sizeof m);c.flags=PSX_PRESENTATION_CAMERA_VIEW_LINEAR;
            if(!inverse_linear(c.view_linear,inverse))return -1;}
        const double xs[3][3]={{10.25,20.5,300},{191,119,4000},{370.75,233,812}};
        for(const auto& q:xs) {
            double view[3];if(!reproject_point(c,inverse,c,q[0],q[1],q[2],view))return -1;
            double v[3]={view[0],view[1],view[2]};
            if(c.flags) for(unsigned r=0;r<3;++r){v[r]=0;for(unsigned k=0;k<3;++k)v[r]+=c.view_linear[r*3+k]*view[k];}
            worst=std::max(worst,std::max(std::abs(c.center_x+c.focal_x*v[0]/v[2]-q[0]),std::abs(c.center_y+c.focal_y*v[1]/v[2]-q[1])));
            // into a moved camera: same world point
            PsxPresentationCamera b=c;b.pose.position[0]+=40;b.pose.rotation[0]=std::cos(.25);b.pose.rotation[2]=std::sin(.25);
            double vb[3],world[3],back[3];
            if(!reproject_point(c,inverse,b,q[0],q[1],q[2],vb) || !psx_presentation_pose_point(&b.pose,vb,0,world))return -1;
            double vc[3];if(!reproject_point(c,inverse,c,q[0],q[1],q[2],vc) || !psx_presentation_pose_point(&c.pose,vc,0,back))return -1;
            for(unsigned k=0;k<3;++k)worst=std::max(worst,std::abs(world[k]-back[k])/q[2]);
        }
    }
    return worst;
}
// Test accessor: PSX_X_INTERP_CAMERA_ORTHO. The sheared camera matrix logged in the user's session
// (rows unit length, row1.row2 = -0.0036) must be refused by the strict pose check, accepted by camera_ortho, and
// project world points exactly like the native matrix (view = L p + t). A strongly sheared matrix must be refused.
// Returns the worst relative view error (or -1 when a step behaved wrongly).
// PSX_X_INTERP_INSTANCE_TRACK: one coin record draws 3 copies; the first one is culled in the next frame, then a new
// copy appears in front of the others. Returns 0, or the number of the failed check.
extern "C" int ape_presentation_instance_track_selftest() {
    const auto words=[](uint32_t out[8],double angle,int32_t x,int32_t y,int32_t z) {
        const double c=std::cos(angle),s=std::sin(angle);
        const int16_t m[9]={int16_t(std::lround(4096*c)),0,int16_t(std::lround(4096*s)),0,4096,0,int16_t(std::lround(-4096*s)),0,int16_t(std::lround(4096*c))};
        for(unsigned i=0;i<5;++i)out[i]=uint16_t(m[2*i]) | (i<4 ? uint32_t(uint16_t(m[2*i+1]))<<16 : 0u);
        out[5]=uint32_t(x);out[6]=uint32_t(y);out[7]=uint32_t(z);
    };
    uint64_t next_source=4;
    // copies: (angle, x) per copy in submission order; every copy has 2 batches (same matrix), all drawn.
    const auto frame=[&](Frame& f,uint64_t serial,const std::vector<std::pair<double,int32_t>>& copies) {
        f.clear(serial);f.epoch=77;
        for(const auto& c:copies)for(unsigned k=0;k<2;++k) {
            Batch b{};b.source=next_source;next_source+=4;b.kind=Rigid;b.lifetime=(uint64_t(1)<<63)|5;b.descriptor=0x800F4D30u;
            b.asset=0x8010F95Cu;b.bone=0;b.vertex_count=3;
            words(b.matrix,c.first,c.second,-200,3000);words(b.camera,0,100,50,-500);words(b.lens,0,0,0,0);
            f.batches.push_back(b);
            Packet p{};p.source[0]=b.source;p.source[1]=b.source+1;p.source[2]=b.source+2;f.packets.push_back(p);
        }
    };
    const auto ids=[](const Frame& f) {std::vector<uint32_t> v;for(size_t i=0;i<f.batches.size();i+=2)v.push_back(f.batches[i].instance);return v;};
    const bool key_was=interp_instance_key.exchange(true),track_was=interp_instance_track.exchange(true);
    instance_track_groups.clear();instance_track_epoch=0;
    int fail=0;
    auto f1=std::make_unique<Frame>(),f2=std::make_unique<Frame>(),f3=std::make_unique<Frame>(),f4=std::make_unique<Frame>();
    frame(*f1,10,{{0,0},{0,1000},{0,2000}});assign_instances(*f1);
    if(ids(*f1)!=std::vector<uint32_t>{0,1,2})fail=1;                         // first sighting: submission order
    for(size_t i=0;!fail && i<f1->batches.size();i+=2)if(f1->batches[i].instance!=f1->batches[i+1].instance)fail=2;
    frame(*f2,11,{{.1,1000},{.1,2000}});if(!fail)assign_instances(*f2);
    if(!fail && ids(*f2)!=std::vector<uint32_t>{1,2})fail=3;                  // culled first copy: the others keep 1, 2
    frame(*f3,12,{{.2,-3000},{.2,1000},{.2,2000}});if(!fail)assign_instances(*f3);
    if(!fail && ids(*f3)!=std::vector<uint32_t>{0,1,2})fail=4;                // new copy: a number f2 did not use (0)
    frame(*f4,13,{{.2+1.6,-3000},{.2+1.6,1000},{.2+1.6,2000}});if(!fail)assign_instances(*f4);
    if(!fail && ids(*f4)!=std::vector<uint32_t>{0,1,2})fail=5;                // fast spin, same origins: order kept
    // Without tracking the culled frame renumbers (the regression this switch fixes).
    interp_instance_track=false;
    frame(*f2,14,{{.1,1000},{.1,2000}});if(!fail)assign_instances(*f2);
    if(!fail && ids(*f2)!=std::vector<uint32_t>{0,1})fail=6;
    interp_instance_key=key_was;interp_instance_track=track_was;instance_track_groups.clear();instance_track_epoch=0;
    return fail;
}
extern "C" double ape_presentation_camera_ortho_selftest() {
    const double lens[3]={1,3040.0/4096.0,1};
    const int16_t native[9]={3367,0,2364,762,2746,-1088,-2136,1781,3041};
    double l[9],t[3]={-1200.5,800.25,5400};
    for(unsigned i=0;i<9;++i)l[i]=native[i]/4096.0/lens[i/3];
    double n[9];
    for(unsigned row=0;row<3;++row){const double len=std::hypot(std::hypot(l[row*3],l[row*3+1]),l[row*3+2]);for(unsigned c=0;c<3;++c)n[row*3+c]=l[row*3+c]/len;}
    PsxPresentationPose strict{};const double zero[3]={0,0,0};
    if(psx_presentation_pose_from_matrix(&strict,n,zero,1))return -1; // the strict check must refuse it
    PsxPresentationCamera c{};
    if(!camera_ortho(l,t,c))return -1;
    double inverse[9];if(!inverse_linear(c.view_linear,inverse))return -1;
    double worst=0;
    const double points[3][3]={{0,0,0},{1500,-300,-2000},{-4000,250,7000}};
    for(const auto& p:points) {
        double expect[3],rel[3],view[3],got[3];
        for(unsigned r=0;r<3;++r){expect[r]=t[r];for(unsigned k=0;k<3;++k)expect[r]+=l[r*3+k]*p[k];}
        for(unsigned k=0;k<3;++k)rel[k]=p[k]-c.pose.position[k];
        PsxPresentationPose rot=c.pose;for(double& v:rot.position)v=0;
        if(!psx_presentation_pose_point(&rot,rel,1,view))return -1;
        for(unsigned r=0;r<3;++r){got[r]=0;for(unsigned k=0;k<3;++k)got[r]+=c.view_linear[r*3+k]*view[k];}
        double scale=0;for(unsigned r=0;r<3;++r)scale=std::max(scale,std::abs(expect[r]));
        for(unsigned r=0;r<3;++r)worst=std::max(worst,std::abs(got[r]-expect[r])/std::max(1.0,scale));
    }
    double sheared[9];std::memcpy(sheared,l,sizeof sheared);sheared[3]+=.2;
    PsxPresentationCamera d{};if(camera_ortho(sheared,t,d))return -1; // 0.2 shear is not a camera
    return worst;
}
namespace {
int interp_camera_ortho_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_camera_ortho,"orthonormalized pose for slightly sheared native cameras",v,m,c);}
struct CameraOrthoInit {CameraOrthoInit() {
    const char* e=std::getenv("PSX_X_INTERP_CAMERA_ORTHO");interp_camera_ortho=e && *e && std::strcmp(e,"0")!=0;
    std::fprintf(stderr,"[interp] PSX_X_INTERP_CAMERA_ORTHO %s (slightly sheared native cameras use their nearest rotation + exact view_linear instead of a native tick; live key PSX_X_INTERP_CAMERA_ORTHO=0|1)%c",interp_camera_ortho.load()?"ON":"OFF",10);
    std::fflush(stderr);
    psx_live_register("PSX_X_INTERP_CAMERA_ORTHO",interp_camera_ortho_live);
}} camera_ortho_init;
int interp_screen_lerp_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_screen_lerp,"screen-space blend of matched depth-less effect primitives",v,m,c);}
struct ScreenLerpInit {ScreenLerpInit() {
    const char* e=std::getenv("PSX_X_INTERP_SCREEN_LERP");interp_screen_lerp=e && *e && std::strcmp(e,"0")!=0;
    std::fprintf(stderr,"[interp] PSX_X_INTERP_SCREEN_LERP %s (depth-less effect sprites/lines matched to the older frame and blended in screen space; live key PSX_X_INTERP_SCREEN_LERP=0|1)%c",interp_screen_lerp.load()?"ON":"OFF",10);
    std::fflush(stderr);
    psx_live_register("PSX_X_INTERP_SCREEN_LERP",interp_screen_lerp_live);
}} screen_lerp_init;
} // namespace (reopened below)
namespace {
} // namespace (reopened below)
// Test/diagnostic accessor (cumulative since boot): VERIFY compares, mismatches, pair builds, alpha reuses.
extern "C" void ape_presentation_fast_stats(uint64_t* compares,uint64_t* mismatches,uint64_t* builds,uint64_t* reuses) {
    if(compares)*compares=interp_fast_total[0];
    if(mismatches)*mismatches=interp_fast_mismatches.load();
    if(builds)*builds=interp_fast_total[1];
    if(reuses)*reuses=interp_fast_total[2];
}
namespace {
// PSX_X_INTERP_POLYLINES (OFF by default; live key PSX_X_INTERP_POLYLINES=0|1; needs PSX_X_INTERP_LINES). A GP0
// polyline (0x48/0x58 family) made build_geometry_draws give up the whole interpolated image ("unsupported native
// command requires whole-image fallback": Coral Cave near the shore, 26 frames per 50 s run). With the switch ON
// it is drawn as its segments at native positions instead. The line test in build_geometry_draws
// (ape_presentation_capture.cpp, a CONTRACT file) is redirected here with the function-like macro below, like
// interpolated_phase: the contract file stays byte-identical. capture_list (above the include) is unaffected.
inline bool interp_line_or_polyline(unsigned op,uint32_t words) {
    if((op&0xE8u)==0x40u && words==((op&16u)?4u:3u))return true;
    return interp_polylines.load(std::memory_order_relaxed) && (op&0xE8u)==0x48u && words>=((op&16u)?5u:4u);
}
#define plain_line(op_value,words_value) interp_line_or_polyline(op_value,words_value)
// PSX_X_INTERP_LINES: one GP0 single line (0x40-0x47 mono, 0x50-0x57 shaded)
// as the same 1-native-pixel quad as the Vulkan line path (line_quad). Endpoints
// with GTE sources are sampled like polygon corners (near-plane clipped); others
// stay at the newer frame's native position. false = whole frame fails.
bool append_interp_line(const Frame& f,const GeometrySamples* geometry,const GpuDrawingEnvironment& env,
    const Packet& p,const uint32_t* w,float color5,std::vector<PsxPresentationTriangle>& triangles,
    std::vector<PsxPresentationMaterial>& materials,uint32_t& sampled_triangles,const char*& error) {
    const unsigned op=w[0]>>24;
    if(op&8u) {
        // PSX_X_INTERP_POLYLINES: a polyline (0x48-0x4F mono, 0x58-0x5F shaded; the packet ends with its
        // terminator word) is drawn as its single-line segments, each at the newer frame's native position.
        const bool shaded_poly=(op&16u)!=0;
        const unsigned vertices=shaded_poly?(p.words-1)/2:p.words-2;
        Packet segment=p;for(auto& token:segment.source)token=0;segment.words=shaded_poly?4:3;
        for(unsigned i=0;i+1<vertices;++i) {
            uint32_t seg[4];
            if(shaded_poly) {
                seg[0]=(w[2*i]&0xFFFFFFu)|((op&~8u)<<24);seg[1]=w[2*i+1];seg[2]=w[2*i+2]&0xFFFFFFu;seg[3]=w[2*i+3];
            } else {seg[0]=(w[0]&0xFFFFFFu)|((op&~8u)<<24);seg[1]=w[1+i];seg[2]=w[2+i];}
            if(!append_interp_line(f,nullptr,env,segment,seg,color5,triangles,materials,sampled_triangles,error))return false;
        }
        ++polyline_drawn;return true;
    }
    const bool shaded=(op&16)!=0;
    PsxPresentationMaterial m{};m.texture_version=f.texture_version;m.filter=f.filter;
    m.texture_window=env.texture_window;m.texpage=uint16_t(env.mode&511);
    m.semi=(op&2)?int16_t((env.mode>>5)&3):-1;
    if(env.mode&(1u<<11))m.flags|=PSX_PRESENTATION_MASK_SET;
    if(env.mode&(1u<<12))m.flags|=PSX_PRESENTATION_MASK_CHECK;
    if((env.mode&(1u<<9)) && shaded)m.flags|=PSX_PRESENTATION_DITHER;
    m.clip[0]=int16_t(env.area.left);m.clip[1]=int16_t(env.area.top);
    m.clip[2]=int16_t(env.area.right);m.clip[3]=int16_t(env.area.bottom);
    m.uv_limits[0]=m.uv_limits[1]=255;
    const uint32_t colors[2]={w[0],shaded?w[2]:w[0]};
    double px[2],py[2];float col[2][3];
    for(unsigned i=0;i<2;++i) {
        const uint32_t xy=w[1+i*(shaded?2u:1u)];
        px[i]=((int32_t(xy&2047)^1024)-1024);py[i]=((int32_t((xy>>16)&2047)^1024)-1024);
        for(unsigned k=0;k<3;++k)col[i][k]=float((colors[i]>>(k*8+3))&31)*color5;
    }
    if(std::fabs(px[1]-px[0])>=1024 || std::fabs(py[1]-py[0])>=512)return true; // psx_gpu_line_oversize
    px[0]+=env.area.offset_x;px[1]+=env.area.offset_x;py[0]+=env.area.offset_y;py[1]+=env.area.offset_y;
    const PsxPresentationSample* a=nullptr;const PsxPresentationSample* b=nullptr;
    if(geometry && p.source[0] && p.source[1]) {
        const auto fa=geometry->vertices.find(p.source[0]),fb=geometry->vertices.find(p.source[1]);
        if(fa!=geometry->vertices.end() && fb!=geometry->vertices.end()) {a=&fa->second;b=&fb->second;}
    }
    if(a && b) {
        auto camera=geometry->camera;camera.center_x+=env.area.offset_x;camera.center_y+=env.area.offset_y;
        double va[3],vb[3];for(unsigned k=0;k<3;++k) {va[k]=a->view[k];vb[k]=b->view[k];}
        const double near_z=camera.near_z;
        if(va[2]<near_z && vb[2]<near_z) {++line_culled;return true;}
        float ca[3],cb[3];for(unsigned k=0;k<3;++k) {ca[k]=col[0][k];cb[k]=col[1][k];}
        if(va[2]<near_z || vb[2]<near_z) {
            const double t=(near_z-va[2])/(vb[2]-va[2]);
            double* moved=va[2]<near_z?va:vb;float* moved_color=va[2]<near_z?ca:cb;
            for(unsigned k=0;k<3;++k) {moved[k]=va[k]+(vb[k]-va[k])*t;moved_color[k]=float(ca[k]+(cb[k]-ca[k])*t);}
        }
        px[0]=camera.focal_x*va[0]/va[2]+camera.center_x;py[0]=camera.focal_y*va[1]/va[2]+camera.center_y;
        px[1]=camera.focal_x*vb[0]/vb[2]+camera.center_x;py[1]=camera.focal_y*vb[1]/vb[2]+camera.center_y;
        if(!std::isfinite(px[0]) || !std::isfinite(py[0]) || !std::isfinite(px[1]) || !std::isfinite(py[1])) {
            error="invalid sampled line";return false;
        }
        for(unsigned k=0;k<3;++k) {col[0][k]=ca[k];col[1][k]=cb[k];}
        ++line_sampled;++sampled_triangles;
    } else ++line_native;
    const double dx=px[1]-px[0],dy=py[1]-py[0],len=dx*dx+dy*dy;
    double nx=0.5,ny=0.5;
    if(len>0.0001) {const double il=0.5/std::sqrt(len);nx=-dy*il;ny=dx*il;}
    PsxPresentationDrawVertex q[4]{};
    const double qx[4]={px[0]+nx,px[1]+nx,px[1]-nx,px[0]-nx},qy[4]={py[0]+ny,py[1]+ny,py[1]-ny,py[0]-ny};
    for(unsigned j=0;j<4;++j) {
        q[j].x=qx[j];q[j].y=qy[j];
        for(unsigned k=0;k<3;++k)q[j].color[k]=col[(j==1||j==2)?1:0][k];
        q[j].color[3]=1;
    }
    const uint32_t resource=uint32_t(materials.size());materials.push_back(m);
    const unsigned order[2][3]={{0,1,2},{0,2,3}};
    for(unsigned j=0;j<2;++j) {
        PsxPresentationTriangle t{};t.identity=p.address;t.resource=resource;t.flags=PSX_PRESENTATION_AFFINE_UV;
        for(unsigned k=0;k<3;++k)t.vertices[k]=q[order[j][k]];
        triangles.push_back(t);
    }
    return true;
}
// PSX_X_INTERP_PHASES (OFF by default; live key PSX_X_INTERP_PHASES=0|1): also interpolate game phases 11 and 13
// (byte 0x800F447C). Phase 11 = Spike fell off the level (camera holds, Spike falls, then the screen fades to
// black); phase 13 = respawn at the last spot while the screen fades back in. Both draw the ordinary 3D scene
// with the in-level camera, so the usual pair / binding / camera checks decide per frame like in phase 3.
// The respawn cut (11 -> 13) happens on a black screen. The phase whitelist itself is the
// `interpolated_phase` lambda in prepare_live (ape_presentation_capture.cpp, a CONTRACT file): its two call sites
// are redirected here by the function-like macro below (the lambda's declaration `interpolated_phase=` is not a
// macro call), so the contract file stays byte-identical. OFF => exactly the original set {2,3,4,5,6}.
std::atomic<bool> interp_extra_phases{false};
// Cutscene/menu phases (helper cutscene, session 20261206-s4): a bit per phase code, set by the
// cutscene switches (see "PSX_X_INTERP_SCENES" below) and by the diag list
// PSX_X_INTERP_PHASE_LIST="a,b,c". 0 (default) = unchanged behaviour.
std::atomic<uint64_t> interp_scene_phase_mask{0};
inline bool interp_phase_allowed_x(uint32_t phase) {
    if(phase==3 || phase==2 || phase==4 || phase==5 || phase==6)return true;
    if(phase<64 && (interp_scene_phase_mask.load(std::memory_order_relaxed)>>phase&1))return true;
    return (phase==11 || phase==13) && interp_extra_phases.load(std::memory_order_relaxed);
}
#define interpolated_phase(phase_value) interp_phase_allowed_x(phase_value)
int interp_phases_live(const char* value,char* msg,size_t cap) {
    if(!value || (std::strcmp(value,"0") && std::strcmp(value,"1")))return -1;
    const bool on=value[0]=='1',was=interp_extra_phases.exchange(on);
    std::snprintf(msg,cap,"interpolate phases 11/13 (fall off + respawn) %s (was %s)",on?"ON":"OFF",was?"ON":"OFF");
    return 0;
}
struct InterpPhasesInit {
    InterpPhasesInit() {
        const char* value=std::getenv("PSX_X_INTERP_PHASES");
        interp_extra_phases=value && *value && std::strcmp(value,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_PHASES %s (phases 11/13 = fall off + respawn interpolated; live key PSX_X_INTERP_PHASES=0|1)\n",
            interp_extra_phases.load()?"ON":"OFF");
        std::fflush(stderr);
        psx_live_register("PSX_X_INTERP_PHASES",interp_phases_live);
        {
            const char* v=std::getenv("PSX_X_INTERP_SCENE_CUT");
            interp_scene_cut_on=v && *v && std::strcmp(v,"0")!=0;
            std::fprintf(stderr,"[interp] PSX_X_INTERP_SCENE_CUT %s (camera step far above the previous step = cut, shown native; live key PSX_X_INTERP_SCENE_CUT=0|1)\n",
                interp_scene_cut_on.load()?"ON":"OFF");
            psx_live_register("PSX_X_INTERP_SCENE_CUT",[](const char* value,char* msg,size_t cap)->int {
                if(!value || (std::strcmp(value,"0") && std::strcmp(value,"1")))return -1;
                const bool on=value[0]=='1',was=interp_scene_cut_on.exchange(on);
                std::snprintf(msg,cap,"scene camera cut test %s (was %s)",on?"ON":"OFF",was?"ON":"OFF");return 0;});
            const char* d=std::getenv("PSX_X_INTERP_CUT_DIAG");
            interp_cut_diag=d && *d=='1';
            if(interp_cut_diag)std::fprintf(stderr,"[interp] PSX_X_INTERP_CUT_DIAG ON (diag: [interp-cam] line per pair)\n");
            std::fflush(stderr);
        }
        if(const char* list=std::getenv("PSX_X_INTERP_PHASE_LIST")) {
            uint64_t mask=0;
            for(const char* p=list;*p;) {char* end=nullptr;const long v=std::strtol(p,&end,10);if(end==p){++p;continue;}
                if(v>=0 && v<64)mask|=1ull<<v;p=end;}
            interp_scene_phase_mask|=mask;
            std::fprintf(stderr,"[interp] PSX_X_INTERP_PHASE_LIST %s (diag: extra interpolated phases, mask %016llx)\n",list,(unsigned long long)mask);
            std::fflush(stderr);
        }
    }
} interp_phases_init;
// ---- cutscene / menu phase switches (helper cutscene, session 20261206-s4) -------------------------
// Each switch adds game phases (byte 0x800F447C) to the interpolated set; OFF by default, boot line, live key.
// The per-pair guards stay in force in these phases exactly as in play (pair adjacency, display binding,
// world-camera binding, rigid camera, camera cut), so screens without a 3D camera (text, black, 2D) stay native.
//   PSX_X_INTERP_INTRO  phases 1, 24, 25: level entry (fade-in from black, fly-in camera, Spike's arrival).
//   PSX_X_INTERP_MENUS  phase 7: Time Station stage select (3D level models, era camera moves) and the screens
//                       around it (Natalie's info screens are 2D/blank and stay native through the guards).
//   PSX_X_INTERP_TITLE  phase 0: title and the in-engine opening scenes (Specter, monkeys, Spike); needs
//                       PSX_X_INTERP_EMPTY_SKIP (the opening submits an empty second list every frame).
//   PSX_X_INTERP_CATCH  phases 16, 18, 19, 20, 8: monkey catch and the level-clear sequence.
struct SceneSwitch {const char* key;uint64_t mask;const char* what;std::atomic<bool> on{false};};
SceneSwitch scene_switches[]={
    {"PSX_X_INTERP_INTRO",(1ull<<1)|(1ull<<24)|(1ull<<25),"phases 1/24/25 = level entry fade-in, fly-in camera, arrival"},
    {"PSX_X_INTERP_MENUS",(1ull<<7),"phase 7 = stage select menu"},
    {"PSX_X_INTERP_TITLE",(1ull<<0),"phase 0 = title + in-engine opening scenes"},
    {"PSX_X_INTERP_CATCH",(1ull<<16)|(1ull<<18)|(1ull<<19)|(1ull<<20)|(1ull<<8),"phases 16/18/19/20/8 = monkey catch + level clear"},
};
uint64_t scene_list_mask=0; // PSX_X_INTERP_PHASE_LIST (diag), boot only
void scene_mask_update() {
    uint64_t m=scene_list_mask;
    for(auto& s:scene_switches)if(s.on.load())m|=s.mask;
    interp_scene_phase_mask=m;
}
int scene_switch_live(SceneSwitch& s,const char* value,char* msg,size_t cap) {
    if(!value || (std::strcmp(value,"0") && std::strcmp(value,"1")))return -1;
    const bool on=value[0]=='1',was=s.on.exchange(on);scene_mask_update();
    std::snprintf(msg,cap,"%s %s (was %s): %s",s.key,on?"ON":"OFF",was?"ON":"OFF",s.what);return 0;
}
// PSX_X_INTERP_EMPTY_SKIP (OFF by default; live key): a submitted list with no GP0 words at all, drawn into the
// same draw area as the previous kept submission, changes no pixel. Some scenes submit one every frame after the
// real list (opening cutscene, Natalie screens), so every adjacent pair is (scene, empty) or (empty, scene) and
// fails the display/camera binding. ON: such a submission is not kept as a frame for pairing (the native GPU still
// executes it as always; only the presentation capture ignores it), so pairs become (scene N, scene N+1).
std::atomic<bool> interp_empty_skip{false};
std::atomic<uint64_t> empty_skipped{0};
bool empty_area_valid=false;GpuDrawArea empty_last_area{};
// Called from finish() for every completed submission (gpu capture on); true = drop it (reuse its serial).
bool interp_skip_empty_submission(const Frame& f) {
    {
        // [interp-scene] 5 s line (only when one of this helper's switches is on): skipped submissions, cuts.
        static uint64_t win_ms=0;const uint64_t now_ms=SDL_GetTicks();
        if(!win_ms)win_ms=now_ms;
        if(now_ms-win_ms>=5000) {
            win_ms=now_ms;
            if(interp_empty_skip.load() || interp_scene_cut_on.load() || interp_scene_phase_mask.load()) {
                std::fprintf(stderr,"[interp-scene] t=%.1fs phase=%u empty_skipped=%llu scene_cuts=%llu mask=%016llx\n",now_ms/1000.0,f.phase,
                    (unsigned long long)empty_skipped.exchange(0),(unsigned long long)scene_cuts.exchange(0),(unsigned long long)interp_scene_phase_mask.load());
                std::fflush(stderr);
            }
        }
    }
    const auto& a=f.environment.area;
    const bool same=empty_area_valid && a.left==empty_last_area.left && a.top==empty_last_area.top &&
        a.right==empty_last_area.right && a.bottom==empty_last_area.bottom;
    if(interp_empty_skip.load(std::memory_order_relaxed) && f.commands.empty() && f.packets.empty() && !f.invalid_list &&
        !f.overflow && same) {++empty_skipped;return true;}
    empty_last_area=a;empty_area_valid=true;return false;
}
struct SceneSwitchInit {
    SceneSwitchInit() {
        for(auto& s:scene_switches) {
            const char* v=std::getenv(s.key);s.on=v && *v && std::strcmp(v,"0")!=0;
            std::fprintf(stderr,"[interp] %s %s (%s; live key %s=0|1)\n",s.key,s.on.load()?"ON":"OFF",s.what,s.key);
        }
        scene_list_mask=interp_scene_phase_mask.load();scene_mask_update();
        psx_live_register("PSX_X_INTERP_INTRO",[](const char* v,char* m,size_t c)->int {return scene_switch_live(scene_switches[0],v,m,c);});
        psx_live_register("PSX_X_INTERP_MENUS",[](const char* v,char* m,size_t c)->int {return scene_switch_live(scene_switches[1],v,m,c);});
        psx_live_register("PSX_X_INTERP_TITLE",[](const char* v,char* m,size_t c)->int {return scene_switch_live(scene_switches[2],v,m,c);});
        psx_live_register("PSX_X_INTERP_CATCH",[](const char* v,char* m,size_t c)->int {return scene_switch_live(scene_switches[3],v,m,c);});
        const char* e=std::getenv("PSX_X_INTERP_EMPTY_SKIP");interp_empty_skip=e && *e && std::strcmp(e,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_EMPTY_SKIP %s (empty same-area submissions are not paired; live key PSX_X_INTERP_EMPTY_SKIP=0|1)\n",
            interp_empty_skip.load()?"ON":"OFF");
        psx_live_register("PSX_X_INTERP_EMPTY_SKIP",[](const char* value,char* msg,size_t cap)->int {
            if(!value || (std::strcmp(value,"0") && std::strcmp(value,"1")))return -1;
            const bool on=value[0]=='1',was=interp_empty_skip.exchange(on);
            std::snprintf(msg,cap,"empty same-area submissions skipped %s (was %s)",on?"ON":"OFF",was?"ON":"OFF");return 0;});
        std::fflush(stderr);
    }
} scene_switch_init;
} // namespace (reopened below)
// Test accessor: is this phase interpolated with the current switch state.
extern "C" int ape_presentation_phase_interpolated(uint32_t phase) {return interp_phase_allowed_x(phase)?1:0;}
// Test accessor (cutscene helper): scene-cut verdicts and empty-submission skipping on synthetic frames.
// Returns 0 when every expectation holds, else the number of the first failed check. Restores the switches.
extern "C" int ape_presentation_scene_selftest() {
    const bool cut_was=interp_scene_cut_on.exchange(true),skip_was=interp_empty_skip.exchange(true);
    int fail=0;const auto check=[&](bool ok,int id){if(!ok && !fail)fail=id;};
    std::unique_ptr<Frame> f[8];for(auto& p:f)p=std::make_unique<Frame>();
    for(unsigned i=0;i<8;++i)f[i]->serial=1000+i;
    PsxPresentationCamera c{};cut_history={};
    // steady motion 50 units/step, then a 400 unit jump (cut), then the next shot moving 30 units/step
    check(!interp_scene_cut(*f[0],*f[1],c,c,50,0.01),1);  // no history: no verdict
    check(!interp_scene_cut(*f[1],*f[2],c,c,52,0.01),2);
    check(!interp_scene_cut(*f[2],*f[3],c,c,330,0.01),3); // 330 < 6*52+32=344: not a cut
    check(interp_scene_cut(*f[3],*f[4],c,c,4000,0.01),4); // jump far above the previous step: cut
    check(interp_scene_cut(*f[3],*f[4],c,c,4000,0.01),5); // same pair again: same verdict
    check(!interp_scene_cut(*f[4],*f[5],c,c,30,0.01),6);  // first pair after a cut: no history, no verdict
    check(!interp_scene_cut(*f[5],*f[6],c,c,31,0.01),7);
    check(interp_scene_cut(*f[6],*f[7],c,c,31,0.9),8);    // sudden 0.9 rad turn after 0.01: cut
    cut_history={};
    interp_scene_cut_on=false;
    check(!interp_scene_cut(*f[0],*f[1],c,c,10,0.01) && !interp_scene_cut(*f[1],*f[2],c,c,9000,3.0),9); // OFF: never
    cut_history={};
    // empty submissions: dropped only with no words, same area as the last kept one
    empty_area_valid=false;
    f[0]->environment.area={0,0,383,239,0,0};f[0]->commands={0xE1000000u};f[0]->packets.resize(1);
    check(!interp_skip_empty_submission(*f[0]),10);
    f[1]->environment.area=f[0]->environment.area;
    check(interp_skip_empty_submission(*f[1]),11);                       // empty, same area: skipped
    f[2]->environment.area={0,256,383,495,0,256};
    check(!interp_skip_empty_submission(*f[2]),12);                      // empty, other area: kept
    f[3]->environment.area=f[2]->environment.area;f[3]->commands={0x02000000u,0,0};f[3]->packets.resize(1);
    check(!interp_skip_empty_submission(*f[3]),13);                      // words (fill): kept
    interp_empty_skip=false;
    f[4]->environment.area=f[3]->environment.area;
    check(!interp_skip_empty_submission(*f[4]),14);                      // OFF: kept
    empty_area_valid=false;
    interp_scene_cut_on=cut_was;interp_empty_skip=skip_was;
    return fail;
}
// Test accessor (cutscene2 helper): PSX_X_INTERP_SHOT_HOLD decisions on a synthetic pair sequence.
// Returns 0 when every expectation holds, else the number of the first failed check.
extern "C" int ape_presentation_shot_selftest() {
    int fail=0;const auto check=[&](bool ok,int id){if(!ok && !fail)fail=id;};
    ShotState st;uint64_t s=10;
    const auto pair=[&](bool hold,uint32_t ph,bool ok,bool cut=false,uint32_t recover=0,uint64_t skip=0)->bool {
        s+=skip;const bool r=shot_decide(st,hold,recover,1,s,s+1,ph,ph,ok,cut);s+=1;return r;};
    // OFF: shown = raw outcome
    check(pair(false,0,true) && !pair(false,0,false) && pair(false,0,true),1);
    // ON, phase 0: ok, ok, fail -> held for the rest of the shot even when later pairs are ok
    st=ShotState{};
    check(pair(true,0,true) && pair(true,0,true),2);
    check(!pair(true,0,false),3);
    check(!pair(true,0,true) && !pair(true,0,true),4);
    // a camera cut is a boundary: the cut pair is native, the next shot starts interpolated again
    check(!pair(true,0,false,true),5);
    check(pair(true,0,true),6);
    // a gap (pairs refused before sampling) inside the shot holds it
    check(!pair(true,0,true,false,0,1),7);
    // phase change is a boundary
    check(shot_decide(st,true,0,1,s,s+1,0,7,true,false),8);s+=1;
    check(pair(true,7,true),9);
    // play (phase 3) is never held
    st=ShotState{};
    check(pair(true,3,true) && !pair(true,3,false) && pair(true,3,true),10);
    check(pair(true,3,true,false,0,1),11);
    // recovery after n good pairs
    st=ShotState{};
    check(pair(true,0,true,false,2) && !pair(true,0,false,false,2),12);
    check(!pair(true,0,true,false,2) && !pair(true,0,true,false,2),13);
    check(pair(true,0,true,false,2),14);
    // the second release in the same shot needs twice as many good pairs (2 -> 4)
    check(!pair(true,0,false,false,2) && !pair(true,0,true,false,2) && !pair(true,0,true,false,2) && !pair(true,0,true,false,2),25);
    check(!pair(true,0,true,false,2) && pair(true,0,true,false,2),26);
    // a cut resets the release count (first release again after 2)
    check(!pair(true,0,false,true,2) && pair(true,0,true,false,2) && !pair(true,0,false,false,2),27);
    check(!pair(true,0,true,false,2) && !pair(true,0,true,false,2) && pair(true,0,true,false,2),28);
    // epoch change (title reset) is a boundary
    st=ShotState{};pair(true,0,false);
    check(shot_decide(st,true,0,2,s,s+1,0,0,true,false),15);
    // a shot that starts with native pairs turns interpolated once and is not held by them
    st=ShotState{};check(!pair(true,7,false) && !pair(true,7,false) && pair(true,7,true) && pair(true,7,true),23);
    check(!pair(true,7,false) && !pair(true,7,true),24);   // ...but a later native pair holds it
    // flip counting: a cut and the first pair after it are not flicker; a held pair inside the shot is one flip
    st=ShotState{};for(auto& x:shot_stats)x=ShotStats{};
    pair(true,0,true);pair(true,0,true);pair(true,0,false,true);pair(true,0,true);pair(true,0,true);
    check(shot_stats[0].flips==0 && shot_stats[0].cuts==1,16);
    pair(true,0,false);pair(true,0,true);pair(true,0,true);
    check(shot_stats[0].flips==1 && shot_stats[0].held==2,17);
    st=ShotState{};for(auto& x:shot_stats)x=ShotStats{};
    pair(false,0,true);pair(false,0,false);pair(false,0,true);pair(false,0,true,false,0,1);
    check(shot_stats[0].flips==4 && shot_stats[0].gaps==1,18);   // OFF: on, off, on, (gap = off), on
    // PSX_X_INTERP_SPRITE_GUARD detector: the title sky sprite (384x128 at y=-115) in both buffers; a small or on-area sprite is not
    {Frame f;f.environment.area={0,0,383,239,0,0};
     f.commands={0x65bbbbbbu,0xff8d0000u,0x3f5840acu,0x00800180u};f.packets.resize(1);f.packets[0].first=0;f.packets[0].words=4;
     check(frame_offtop_sprite(f),19);
     f.environment.area={0,256,383,495,0,256};check(frame_offtop_sprite(f),20);   // y=-115+256=141 < 256
     f.commands[1]=0x00180040u;check(!frame_offtop_sprite(f),21);                   // y=24+256 inside
     f.commands[1]=0xff8d0000u;f.commands[3]=0x00100100u;check(!frame_offtop_sprite(f),22); // 256x16: small
    }
    for(auto& x:shot_stats)x=ShotStats{};
    return fail;
}
// Test accessor (cutscene2 helper): PSX_X_INTERP_ZOOM on two one-triangle scenes whose focal differs by 0.75.
// Returns 0 when every expectation holds, else the number of the first failed check. Restores the switch.
extern "C" int ape_presentation_zoom_selftest() {
    int fail=0;const auto check=[&](bool ok,int id){if(!ok && !fail)fail=id;};
    const int was=psx_presentation_scene_zoom();
    PsxPresentationCamera ca{},cb{};
    for(auto* c:{&ca,&cb}) {c->pose.rotation[0]=1;for(auto& x:c->pose.scale)x=1;c->center_x=192;c->center_y=120;c->near_z=173;}
    ca.focal_x=259.5;ca.focal_y=256.8;cb.focal_x=260.25;cb.focal_y=257.54;cb.near_z=173.5;
    PsxPresentationScene* sa=psx_presentation_scene_create(1,3,1,4);PsxPresentationScene* sb=psx_presentation_scene_create(1,3,1,4);
    PsxPresentationVertex v[3]{};v[0].position[2]=1000;v[1].position[0]=10;v[1].position[2]=1000;v[2].position[1]=10;v[2].position[2]=1000;
    PsxPresentationObject o{};o.identity=1;o.lifetime=7;o.topology=3;o.vertices=v;o.vertex_count=3;
    o.pose.rotation[0]=1;for(auto& x:o.pose.scale)x=1;
    const uint32_t dummy=0;uint32_t res=0;
    const auto build=[&](PsxPresentationScene* sc,uint64_t tick,const PsxPresentationCamera& c) {
        return psx_presentation_scene_begin(sc,1,tick,&c) && psx_presentation_scene_resource(sc,&dummy,4,&res) &&
            psx_presentation_scene_append(sc,&o) && psx_presentation_scene_seal(sc);};
    check(sa && sb && build(sa,1,ca) && build(sb,2,cb),1);
    PsxPresentationSample out[3]{};PsxPresentationCamera cam{};
    psx_presentation_scene_set_zoom(0);
    check(psx_presentation_scene_sample(sa,sb,.5,&cam,out,3) && !out[0].interpolated && cam.focal_x==cb.focal_x,2); // OFF: refused
    psx_presentation_scene_set_zoom(1);
    check(psx_presentation_scene_sample(sa,sb,.5,&cam,out,3) && out[0].interpolated,3);
    check(std::fabs(cam.focal_x-259.875)<1e-9 && std::fabs(cam.near_z-173.25)<1e-9,4);                             // blended
    check(psx_presentation_scene_sample(sa,sb,0,&cam,out,3) && cam.focal_x==ca.focal_x && cam.focal_y==ca.focal_y,5);  // exact ends
    check(psx_presentation_scene_sample(sa,sb,1,&cam,out,3) && cam.focal_x==cb.focal_x && cam.near_z==cb.near_z,6);
    cb.focal_x=300;check(build(sb,2,cb) && psx_presentation_scene_sample(sa,sb,.5,&cam,out,3) && !out[0].interpolated,7); // big jump: cut
    psx_presentation_scene_destroy(sa);psx_presentation_scene_destroy(sb);
    psx_presentation_scene_set_zoom(was);
    return fail;
}
namespace {
// diag (playtest, session 20261206-s4): which polygons of the newest published frame carry no source token
// (= drawn at the newer frame's native position in an interpolated image, i.e. they move at 30 Hz).
// Registered only with PSX_X_PLAYTEST_DIAG=1.
//   {"cmd":"mod_cmd","name":"ape.playtest","args":"unknown <path>"}  -> writes one line per material group
//   (opcode, texpage, clut, count, screen bbox, summed screen area, first packet addresses) to <path>;
//   the reply has the frame totals (polygons/area: mapped, partial, unknown, ui).
// Read-only: copies nothing out of the frame but counts; changes no sampled value.
namespace {
int playtest_command(const char* args,char* reply,int cap) {
    if(args && !std::strcmp(args,"env")) {
        // Draw areas/offsets/phase of the two newest published frames (the "display binding" check input).
        std::lock_guard<std::mutex> lock(published_mutex);
        const Frame* f[2]={previous_gpu_frame.get(),published.get()};int n=0;
        n+=std::snprintf(reply+n,size_t(cap-n),"{\"frames\":[");
        for(unsigned i=0;i<2 && n<cap;++i) {
            if(!f[i]){n+=std::snprintf(reply+n,size_t(cap-n),"%snull",i?",":"");continue;}
            const auto& a=f[i]->environment.area;
            n+=std::snprintf(reply+n,size_t(cap-n),"%s{\"serial\":%llu,\"phase\":%u,\"area\":[%d,%d,%d,%d],\"offset\":[%d,%d],\"packets\":%zu}",i?",":"",
                (unsigned long long)f[i]->serial,f[i]->phase,int(a.left),int(a.top),int(a.right),int(a.bottom),int(a.offset_x),int(a.offset_y),f[i]->packets.size());
        }
        if(n<cap)std::snprintf(reply+n,size_t(cap-n),"]}");
        return 0;
    }
    if(!args || std::strncmp(args,"unknown ",8)) {std::snprintf(reply,size_t(cap),"{\"error\":\"usage: unknown <path>\"}");return 0;}
    struct Group {unsigned op=0,texpage=0,clut=0,n=0,tokens=0,live_tokens=0,words=0,depth=0,synthetic=0;int x0=1<<20,y0=1<<20,x1=-(1<<20),y1=-(1<<20);double area=0;uint32_t addr[4]{};};
    std::map<std::tuple<unsigned,unsigned,unsigned>,Group> groups;
    unsigned counts[4]{};double areas[4]{};uint64_t serial=0;uint32_t phase=0;
    {
        std::lock_guard<std::mutex> lock(published_mutex);
        const Frame* f=published.get();
        if(!f) {std::snprintf(reply,size_t(cap),"{\"error\":\"no published frame\"}");return 0;}
        serial=f->serial;phase=f->phase;
        for(const Packet& p:f->packets) {
            const uint32_t* w=f->commands.data()+p.first;const unsigned op=w[0]>>24;
            if((op&0xE0u)!=0x20u)continue;
            const bool texture=(op&4)!=0,shaded=(op&16)!=0;
            const unsigned n=(op&8)?4:3,stride=1+unsigned(texture)+unsigned(shaded);
            if(p.words!=n*stride+unsigned(!shaded))continue;
            unsigned known=0,synthetic=0,depth=0;for(unsigned i=0;i<n;++i) {known+=p.source[i]!=0 && !(p.source[i]>>63);synthetic+=(p.source[i]>>63)!=0;depth+=p.q[i]>0;}
            int xs[4],ys[4];
            for(unsigned j=0;j<n;++j) {const uint32_t xy=w[1+j*stride];xs[j]=(int32_t(xy&2047)^1024)-1024;ys[j]=(int32_t((xy>>16)&2047)^1024)-1024;}
            const auto tri=[&](unsigned a,unsigned b,unsigned c) {return std::fabs(double(xs[b]-xs[a])*(ys[c]-ys[a])-double(xs[c]-xs[a])*(ys[b]-ys[a]))*.5;};
            const double area=tri(0,1,2)+(n==4?tri(1,2,3):0.0);
            const unsigned cls=p.ui?3:known==n?0:known?1:2;
            ++counts[cls];areas[cls]+=area;
            if(cls!=2)continue;
            const unsigned texpage=texture?(w[2+stride]>>16)&0xFFFFu:0,clut=texture?w[2]>>16:0;
            Group& g=groups[std::make_tuple(op&~3u,texpage,clut)];
            g.op=op;g.texpage=texpage;g.clut=clut;
            if(g.n<4)g.addr[g.n]=p.address;
            for(unsigned j=0;j<n;++j) {
                // Lineage still in the packet word now (the published frame's list may be overwritten by then:
                // live_tokens counts words whose shadow still matches and carries a token).
                const uint32_t a=p.address+4*(1+j*stride);++g.words;
                if(psx_mod_read_word(a)==w[1+j*stride]) {if(pgxp_load_source(a,w[1+j*stride]))++g.live_tokens;}
                else ++g.tokens; // word changed since capture (next frame reused the buffer)
            }
            ++g.n;g.area+=area;g.depth+=depth==n;g.synthetic+=synthetic==n;
            for(unsigned j=0;j<n;++j) {g.x0=std::min(g.x0,xs[j]);g.y0=std::min(g.y0,ys[j]);g.x1=std::max(g.x1,xs[j]);g.y1=std::max(g.y1,ys[j]);}
        }
    }
    std::vector<Group> list;for(auto& e:groups)list.push_back(e.second);
    std::sort(list.begin(),list.end(),[](const Group& a,const Group& b){return a.area>b.area;});
    if(FILE* out=std::fopen(args+8,"wb")) {
        std::fprintf(out,"{\"serial\":%llu,\"phase\":%u,\"mapped\":[%u,%.0f],\"partial\":[%u,%.0f],\"unknown\":[%u,%.0f],\"ui\":[%u,%.0f]}\n",
            (unsigned long long)serial,phase,counts[0],areas[0],counts[1],areas[1],counts[2],areas[2],counts[3],areas[3]);
        for(const Group& g:list)
            std::fprintf(out,"{\"op\":\"%02X\",\"texpage\":\"%04X\",\"clut\":\"%04X\",\"n\":%u,\"with_depth\":%u,\"reprojected\":%u,\"words\":%u,\"changed\":%u,\"live_tokens\":%u,\"area\":%.0f,\"bbox\":[%d,%d,%d,%d],\"addr\":[\"%08X\",\"%08X\",\"%08X\",\"%08X\"]}\n",
                g.op,g.texpage,g.clut,g.n,g.depth,g.synthetic,g.words,g.tokens,g.live_tokens,g.area,g.x0,g.y0,g.x1,g.y1,g.addr[0],g.addr[1],g.addr[2],g.addr[3]);
        std::fclose(out);
    }
    std::snprintf(reply,size_t(cap),"{\"serial\":%llu,\"phase\":%u,\"groups\":%u,\"mapped\":[%u,%.0f],\"partial\":[%u,%.0f],\"unknown\":[%u,%.0f],\"ui\":[%u,%.0f]}",
        (unsigned long long)serial,phase,unsigned(list.size()),counts[0],areas[0],counts[1],areas[1],counts[2],areas[2],counts[3],areas[3]);
    return 1;
}

struct PlaytestDiagInit {PlaytestDiagInit() {
    const char* v=std::getenv("PSX_X_PLAYTEST_DIAG");
    if(v && *v=='1')psx_mod_register_command("ape.playtest",playtest_command);
}} playtest_diag_init;
} // namespace (playtest diag)
// diag (PSX_X_BIND_PROBE=1, log only): at DrawOTag, why skeletal packets carry no source tag.
// For frames that have original-domain skeletal batches but no packet token resolving to a skeletal batch
// (<=2 lines/s) and for normal frames (<=1 line/5 s): polygon vertex counts by tag state, whether untagged
// XY words equal a skeletal native_xy (value copy that lost its tag) or not (rewritten), the nearest skeletal
// XY offset, and the PGXP store ring's latest store into those words (pc/op/reg/source shadow) as a histogram.
void bind_probe(const Frame& f) {
    static int enabled=-1;
    if(enabled<0) {const char* e=std::getenv("PSX_X_BIND_PROBE");enabled=e && e[0]=='1';
        std::fprintf(stderr,"[x] PSX_X_BIND_PROBE=%s (diag)\n",enabled?"ON":"OFF");}
    if(!enabled)return;
    std::unordered_map<uint64_t,const Batch*> by_source;
    for(const auto& b:f.batches)by_source.emplace(b.source,&b);
    unsigned dom1=0;bool sk_tok=false;
    for(const auto& b:f.batches)if(b.kind==Skeletal && b.root_domain==1 && b.lifetime)++dom1;
    for(const auto& p:f.packets)for(uint64_t t:p.source)if(t) {
        const auto it=by_source.find(t&~uint64_t(3));
        if(it!=by_source.end() && it->second->kind==Skeletal)sk_tok=true;
    }
    unsigned water_tok=0;
    for(const auto& p:f.packets)for(uint64_t t:p.source)if(t) {
        const auto it=by_source.find(t&~uint64_t(3));
        if(it!=by_source.end() && it->second->kind==Subdivision && it->second->edge_style==3)++water_tok;
    }
    const bool has_ref=camera_reference(f)!=nullptr;
    if(!dom1)return;
    const bool miss=!has_ref;
    static uint64_t last_miss=0,last_hit=0;const uint64_t now=SDL_GetTicks();
    if(miss ? (last_miss && now-last_miss<500) : (last_hit && now-last_hit<5000))return;
    (miss?last_miss:last_hit)=now;
    std::unordered_map<uint32_t,const Batch*> xy;
    for(const auto& b:f.batches)if(b.kind==Skeletal)for(unsigned i=0;i<b.vertex_count && i<3;++i)xy.emplace(b.native_xy[i],&b);
    // latest store per word address
    const PGXPStoreRecord* ring=nullptr;uint32_t cap=0;const uint64_t seq=pgxp_store_ring(&ring,&cap);
    std::unordered_map<uint32_t,const PGXPStoreRecord*> latest;
    if(ring && cap) {
        const uint64_t n=std::min<uint64_t>(seq,cap);latest.reserve(size_t(n/4));
        for(uint64_t k=0;k<n;++k) {const PGXPStoreRecord& r=ring[(seq-1-k)%cap];latest.emplace(r.addr&0x1FFFFFFCu,&r);}
    }
    static unsigned water_dump=0;
    unsigned un_water=0,tag_sk=0,tag_other=0,un_match=0,un_nomatch=0,polys=0,polys_untagged=0;
    std::map<std::tuple<uint32_t,unsigned,unsigned,unsigned>,unsigned> hist_un,hist_sk; // pc,op,reg,src_live
    std::map<std::pair<int,int>,unsigned> offsets;
    std::map<unsigned,unsigned> ops_un;
    // Origin of untagged packet words: the latest SWC2 (GTE projection store) of the same value elsewhere.
    std::unordered_map<uint32_t,const PGXPStoreRecord*> gte_by_value;
    if(ring && cap)for(uint64_t k=0;k<std::min<uint64_t>(seq,cap);++k) {
        const PGXPStoreRecord& r=ring[(seq-1-k)%cap];
        if(r.op==0x3A)gte_by_value.emplace(r.value,&r);
    }
    std::map<std::pair<uint32_t,unsigned>,unsigned> origin; // (pc of the projection store, op of packet) -> count
    unsigned printed=0;char samples[1024];samples[0]=0;size_t used=0;
    for(const auto& p:f.packets) {
        const uint32_t* w=f.commands.data()+p.first;const unsigned op=w[0]>>24;
        if((op&0xE0u)!=0x20u)continue;
        const unsigned n=(op&8u)?4u:3u,stride=1u+((op&16u)?1u:0u)+((op&4u)?1u:0u);
        if(p.words!=n*stride+((op&16u)?0u:1u))continue;
        ++polys;bool any=false;
        for(unsigned i=0;i<n;++i) {
            const uint32_t word=w[1+i*stride],addr=(p.address+4*(1+i*stride))&0x1FFFFFFCu;
            const auto rec=latest.find(addr);
            const auto key=[&](){return rec==latest.end()?std::make_tuple(0u,0u,0u,9u):
                std::make_tuple(rec->second->pc,unsigned(rec->second->op),unsigned(rec->second->reg),unsigned(rec->second->src_live));};
            if(p.source[i]) {
                any=true;const auto it=by_source.find(p.source[i]&~uint64_t(3));
                if(it!=by_source.end() && it->second->kind==Skeletal) {++tag_sk;++hist_sk[key()];}
                else ++tag_other;
                continue;
            }
            {const auto g=gte_by_value.find(word);++origin[{g==gte_by_value.end()?0u:g->second->pc,op}];}
            ++ops_un[op];++hist_un[key()];if(water_lookup().count(word))++un_water;
            if(xy.count(word))++un_match;
            else {
                ++un_nomatch;
                const int x=(int(word&2047)^1024)-1024,y=(int((word>>16)&2047)^1024)-1024;
                int best=1<<30,bx=0,by=0;
                for(const auto& e:xy) {
                    const int ex=(int(e.first&2047)^1024)-1024,ey=(int((e.first>>16)&2047)^1024)-1024;
                    const int d=std::abs(x-ex)+std::abs(y-ey);
                    if(d<best) {best=d;bx=x-ex;by=y-ey;}
                }
                if(best<=16)++offsets[{bx,by}];else ++offsets[{9999,9999}];
            }
            if(printed<6 && used<sizeof samples-160) {
                int live=0;uint32_t value=0,flags=0;int32_t x16=0,y16=0;uint16_t z=0;
                const int have=pgxp_debug_shadow(0,addr,&live,&value,&flags,&x16,&y16,&z);
                used+=std::snprintf(samples+used,sizeof samples-used," {a=%06X w=%08X op=%02X m=%d sh=%d/%d v=%08X f=%X st=%08X/%02X/%u/%u}",
                    addr,word,op,int(xy.count(word)),have,live,value,flags,
                    rec==latest.end()?0u:rec->second->pc,rec==latest.end()?0u:unsigned(rec->second->op),
                    rec==latest.end()?0u:unsigned(rec->second->reg),rec==latest.end()?0u:unsigned(rec->second->src_live));
                ++printed;
            }
        }
        if(!any)++polys_untagged;
        if(miss && water_dump<8) {
            unsigned hits=0;for(unsigned i=0;i<n;++i)if(!p.source[i] && water_lookup().count(w[1+i*stride]))++hits;
            if(hits && hits<n) {
                ++water_dump;
                std::fprintf(stderr,"[water-dump] op=%02X addr=%06X",op,p.address);
                for(unsigned i=0;i<n;++i) {
                    const uint32_t word=w[1+i*stride];int best=1<<30,bx=0,by=0;
                    for(const auto& e:water_lookup()) {
                        const int d=std::abs(int16_t(word)-int16_t(e.first))+std::abs(int16_t(word>>16)-int16_t(e.first>>16));
                        if(d<best) {best=d;bx=int16_t(word)-int16_t(e.first);by=int16_t(word>>16)-int16_t(e.first>>16);}
                    }
                    int sk=-1;for(const auto& e:xy) {const int d=std::abs(int16_t(word)-int16_t(e.first))+std::abs(int16_t(word>>16)-int16_t(e.first>>16));if(sk<0||d<sk)sk=d;}
                    std::fprintf(stderr," [%08X tok=%llx in=%d near=%d,%d sk_d=%d]",word,(unsigned long long)p.source[i],int(water_lookup().count(word)),bx,by,sk);
                }
                std::fputc(10,stderr);
            }
        }
    }
    std::fprintf(stderr,"[bindprobe] t=%.3fs %s serial=%llu sk_tok=%d water_tok=%u dom1=%u skel_xy=%zu polys=%u untagged_polys=%u vtx tag_sk=%u tag_other=%u un_match=%u un_nomatch=%u un_water=%u words=%zu ring=%llu",
        now/1000.0,miss?"MISS":"hit",(unsigned long long)f.serial,int(sk_tok),water_tok,dom1,xy.size(),polys,polys_untagged,tag_sk,tag_other,un_match,un_nomatch,un_water,water_lookup().size(),(unsigned long long)seq);
    std::fputs(" | un_ops",stderr);for(const auto& e:ops_un)std::fprintf(stderr," %02X=%u",e.first,e.second);
    const auto top=[](const char* label,const std::map<std::tuple<uint32_t,unsigned,unsigned,unsigned>,unsigned>& h,unsigned limit) {
        std::vector<std::pair<unsigned,std::tuple<uint32_t,unsigned,unsigned,unsigned>>> v;
        for(const auto& e:h)v.push_back({e.second,e.first});
        std::sort(v.begin(),v.end(),[](const auto& a,const auto& b){return a.first>b.first;});
        std::fputs(label,stderr);
        for(unsigned k=0;k<v.size() && k<limit;++k)std::fprintf(stderr," %08X/%02X/r%u/L%u=%u",std::get<0>(v[k].second),
            std::get<1>(v[k].second),std::get<2>(v[k].second),std::get<3>(v[k].second),v[k].first);
    };
    top(" | un_store",hist_un,12);top(" | sk_store",hist_sk,6);
    {
        // Every store into the skeletal vertex table (0x800E7D00..) or the scratchpad table in the last 80k stores.
        std::map<std::tuple<uint32_t,unsigned,unsigned,unsigned>,unsigned> tbl,spad;
        if(ring && cap)for(uint64_t k=0;k<std::min<uint64_t>(seq,std::min<uint64_t>(cap,80000));++k) {
            const PGXPStoreRecord& r=ring[(seq-1-k)%cap];const uint32_t a=r.addr&0x1FFFFFFFu;
            const auto key=std::make_tuple(r.pc,unsigned(r.op),unsigned(r.reg),unsigned(r.src_live));
            if(a>=0x000E7D00u && a<0x000F7D00u)++tbl[key];
            else if(a>=0x1F800000u && a<0x1F800400u)++spad[key];
        }
        top(" | tbl_store",tbl,10);top(" | spad_store",spad,8);
    }
    {
        std::vector<std::pair<unsigned,std::pair<uint32_t,unsigned>>> v;for(const auto& e:origin)v.push_back({e.second,e.first});
        std::sort(v.begin(),v.end(),[](const auto& a,const auto& b){return a.first>b.first;});
        std::fputs(" | un_origin",stderr);
        for(size_t k=0;k<v.size() && k<12;++k)std::fprintf(stderr," %08X/op%02X=%u",v[k].second.first,v[k].second.second,v[k].first);
    }
    std::fputs(" | nomatch_off",stderr);{unsigned k=0;for(const auto& e:offsets)if(k++<10)std::fprintf(stderr," %d,%d=%u",e.first.first,e.first.second,e.second);}
    std::fprintf(stderr," |%s\n",samples);std::fflush(stderr);
}
// diag (gadgets, session 20261206-s4; PSX_X_GADGET_DIAG=1, log only): how each polygon of an interpolated image is
// drawn, and how far linear root-space blending moves skeletal vertices off their bone arc. Runs once per pair,
// on the mid-frame sample (alpha 0.5) of the live path; changes no sampled value.
//  [gadget-diag] t=..s (5 s window) tri interp/snap/native_src/native_unk/ui | skel paired, bone turn >30/60/90
//    degrees, chord error (linear blend vs bone slerp, packet px) mean/max, >1px, >4px | bone pose used/fail
//  {"cmd":"mod_cmd","name":"ape.gadget","args":"dump <path>"} -> the next mid-frame pair writes one JSON line per
//    material group (op/texpage/clut: triangles per class, bbox) and one per skeletal object (descriptor/asset/
//    owner: vertices, paired, max bone turn, chord error mean/max px, screen bbox) to <path>.
std::atomic<bool> gadget_diag_on{false};
std::mutex gadget_dump_mutex;char gadget_dump_path[512];
std::atomic<uint64_t> gd_tri[5]{},gd_skel{0},gd_turn[3]{},gd_chord_n{0},gd_chord_sum{0},gd_chord_max{0},gd_chord1{0},gd_chord4{0},gd_pairs{0};
void gd_slerp(const PsxPresentationPose& a,const PsxPresentationPose& b,double t,PsxPresentationPose& out) {
    for(unsigned i=0;i<3;++i) {out.position[i]=a.position[i]*(1-t)+b.position[i]*t;out.scale[i]=a.scale[i]*(1-t)+b.scale[i]*t;}
    double dot=0,sign=1,wa,wb,n=0;
    for(unsigned i=0;i<4;++i)dot+=a.rotation[i]*b.rotation[i];
    if(dot<0){sign=-1;dot=-dot;}
    if(dot>1)dot=1;
    if(dot>.9995){wa=1-t;wb=t;} else {const double angle=std::acos(dot),inv=1/std::sin(angle);wa=std::sin((1-t)*angle)*inv;wb=std::sin(t*angle)*inv;}
    for(unsigned i=0;i<4;++i){out.rotation[i]=wa*a.rotation[i]+wb*sign*b.rotation[i];n+=out.rotation[i]*out.rotation[i];}
    n=std::sqrt(n);for(unsigned i=0;i<4;++i)out.rotation[i]/=n;
}
// Relative rotation angle (radians) between the bone-in-root orientations of two frames.
double gd_turn_angle(const PsxPresentationPose& r0,const PsxPresentationPose& b0,const PsxPresentationPose& r1,const PsxPresentationPose& b1) {
    // q_rel = conj(r) * b for each frame; angle between the two q_rel.
    const auto mul=[](const double* a,const double* b,double* o) {
        o[0]=a[0]*b[0]-a[1]*b[1]-a[2]*b[2]-a[3]*b[3];o[1]=a[0]*b[1]+a[1]*b[0]+a[2]*b[3]-a[3]*b[2];
        o[2]=a[0]*b[2]-a[1]*b[3]+a[2]*b[0]+a[3]*b[1];o[3]=a[0]*b[3]+a[1]*b[2]-a[2]*b[1]+a[3]*b[0];};
    double c0[4]={r0.rotation[0],-r0.rotation[1],-r0.rotation[2],-r0.rotation[3]},c1[4]={r1.rotation[0],-r1.rotation[1],-r1.rotation[2],-r1.rotation[3]};
    double q0[4],q1[4];mul(c0,b0.rotation,q0);mul(c1,b1.rotation,q1);
    double dot=0;for(unsigned i=0;i<4;++i)dot+=q0[i]*q1[i];
    return 2*std::acos(std::min(1.0,std::fabs(dot)));
}
// diag (round 2): per-present motion tracker. {"cmd":"mod_cmd","name":"ape.gadget","args":"track <seconds> <path> [all]"}
// records, for every live sample (every interpolated present), the screen position of each vertex of Spike
// (800EC1E0) and of every skeletal/rigid model outside the camera domain (held gadgets) -- or of every
// skeletal/rigid model with "all" -- plus, once per new submission, the native packet positions and how many bones
// kept an identical matrix since the previous submission (pose holds). Written as text when the time is up.
//   P t_ns old new alpha ok | V desc bone source_vertex cls(0 interp,1 snap,2 native) x y | N serial t_ns
//   H serial spike_same spike_total gadget_same gadget_total
struct TrackVert {uint32_t desc,bone,sv;uint8_t cls,kind,op;uint32_t asset,address;float x,y;};
struct TrackBone {uint32_t desc,bone,asset;uint32_t m[8];};
struct TrackRec {char kind;uint64_t t,a,b;double alpha;uint32_t c,d;std::vector<TrackVert> v;std::vector<TrackBone> bones;};
std::mutex track_mutex;std::vector<TrackRec> track_recs;std::atomic<uint64_t> track_until{0};bool track_all=false,track_gouraud=false;uint32_t track_tp=0;
char track_path[512];uint64_t track_last_new=0;
bool track_tracked(const Batch& b) {
    if(b.kind!=Skeletal && b.kind!=Rigid)return false;
    if(track_all)return b.descriptor!=0x800F4650u;
    return b.descriptor==0x800EC1E0u || (b.root_domain!=1 && b.descriptor!=0x800F4650u);
}
void track_write() {
    FILE* f=std::fopen(track_path,"w");
    if(f) {
        for(const auto& r:track_recs) {
            if(r.kind=='P')std::fprintf(f,"P %llu %llu %llu %.4f %u\n",(unsigned long long)r.t,(unsigned long long)r.a,(unsigned long long)r.b,r.alpha,r.c);
            else if(r.kind=='N')std::fprintf(f,"N %llu %llu\n",(unsigned long long)r.a,(unsigned long long)r.t);
            else std::fprintf(f,"H %llu %u %u %llu %llu\n",(unsigned long long)r.a,r.c,r.d,(unsigned long long)r.t,(unsigned long long)r.b);
            for(const auto& v:r.v)std::fprintf(f,"V %08X %u %u %u %.2f %.2f %u %02X %08X %08X\n",v.desc,v.bone,v.sv,unsigned(v.cls),v.x,v.y,unsigned(v.kind),unsigned(v.op),v.asset,v.address);
            for(const auto& b:r.bones)std::fprintf(f,"B %08X %u %08X %08X %08X %08X %08X %08X %08X %08X %08X\n",b.desc,b.bone,b.asset,b.m[0],b.m[1],b.m[2],b.m[3],b.m[4],b.m[5],b.m[6],b.m[7]);
        }
        std::fclose(f);
    }
    std::fprintf(stderr,"[gadget-track] wrote %u records to %s (%s)\n",unsigned(track_recs.size()),track_path,f?"ok":"FAILED");std::fflush(stderr);
    track_recs.clear();track_recs.shrink_to_fit();
}
void gadget_track(const Frame& old_frame,const Frame& new_frame,const GeometrySamples& result,bool ok) {
    const uint64_t until=track_until.load(std::memory_order_relaxed);
    if(!until)return;
    std::lock_guard<std::mutex> lock(track_mutex);
    const uint64_t now=interp_now_ns();
    if(now>until) {track_until=0;track_write();return;}
    std::unordered_map<uint64_t,const Batch*> nsrc;for(const auto& batch:new_frame.batches)nsrc.emplace(batch.source,&batch);
    const auto collect=[&](bool native,std::vector<TrackVert>& out) {
        std::unordered_set<uint64_t> seen;
        for(const Packet& p:new_frame.packets) {
            if(p.ui)continue;
            const uint32_t* w=new_frame.commands.data()+p.first;const unsigned op=w[0]>>24;
            if((op&0xE0u)!=0x20u)continue;
            const bool texture=(op&4)!=0,shaded=(op&16)!=0;
            const unsigned n=(op&8)?4:3,stride=1+unsigned(texture)+unsigned(shaded);
            if(p.words!=n*stride+unsigned(!shaded))continue;
            for(unsigned j=0;j<n;++j) {
                const uint64_t tok=p.source[j];if(!tok && (op&0xFCu)!=0x38u)continue;
                if(!track_gouraud && !track_tp && (op&0xFCu)==0x38u && j<2 && (!tok || (tok&ReprojectToken))) {
                    // swing trail head corners (desc 7EA11000): native packet position, or the sample when re-projected
                    TrailRecord tr;
                    if(trail_lookup(new_frame,p,tr) && tr.head) {
                        const uint32_t xy=w[1+j*stride];
                        TrackVert v{0x7EA11000u,0,j,2,9,uint8_t(op),0,p.address,float(((int32_t(xy&2047)^1024)-1024)+p.fraction_x[j]),float(((int32_t((xy>>16)&2047)^1024)-1024)+p.fraction_y[j])};
                        if(!native && tok) {const auto f=result.vertices.find(tok);
                            if(f!=result.vertices.end() && f->second.view[2]>0) {const auto& c=result.camera;
                                v.x=float(c.focal_x*f->second.view[0]/f->second.view[2]+c.center_x);v.y=float(c.focal_y*f->second.view[1]/f->second.view[2]+c.center_y);v.cls=0;}}
                        out.push_back(v);
                    }
                    continue;
                }
                if(!tok)continue;
                const auto nb=nsrc.find(tok&~uint64_t(3));if(nb==nsrc.end())continue;
                if(track_tp?(!texture || ((w[2+stride]>>16)&0xFFFFu)!=track_tp):track_gouraud?((op&0xFCu)!=0x38u || nb->second->descriptor==0x800EC1E0u):!track_tracked(*nb->second))continue;
                const Batch& b=*nb->second;const uint32_t sv=b.source_vertex[tok&3];
                const uint64_t key=(track_gouraud || track_tp)?(uint64_t(p.address)<<2|j):(uint64_t(b.descriptor)<<32)^(uint64_t(b.bone)<<20)^sv^(uint64_t(b.asset)<<44);
                if(!seen.insert(key).second)continue;
                TrackVert v{b.descriptor,b.bone,(track_gouraud || track_tp)?(p.address<<2|j):sv+b.instance*1000u,2,uint8_t(b.kind),uint8_t(op),b.asset,p.address,0,0};
                const uint32_t xy=w[1+j*stride];
                v.x=float(((int32_t(xy&2047)^1024)-1024)+p.fraction_x[j]);v.y=float(((int32_t((xy>>16)&2047)^1024)-1024)+p.fraction_y[j]);
                if(!native) {
                    const auto f=result.vertices.find(tok);
                    if(f!=result.vertices.end() && f->second.view[2]>0) {
                        const auto& c=result.camera;
                        v.x=float(c.focal_x*f->second.view[0]/f->second.view[2]+c.center_x);
                        v.y=float(c.focal_y*f->second.view[1]/f->second.view[2]+c.center_y);
                        v.cls=f->second.interpolated?0:1;
                    }
                }
                out.push_back(v);
            }
        }
    };
    if(new_frame.serial!=track_last_new) {
        track_last_new=new_frame.serial;
        TrackRec n{'N',now,new_frame.serial,0,0,0,0,{},{}};collect(true,n.v);
        {std::unordered_set<uint64_t> bseen;
         for(const auto& b:new_frame.batches)if(track_tracked(b) && bseen.insert((uint64_t(b.descriptor)<<32)^(uint64_t(b.asset)<<12)^b.bone).second) {
             TrackBone tb{b.descriptor,b.bone,b.asset,{}};std::memcpy(tb.m,b.matrix,sizeof tb.m);n.bones.push_back(tb);}}
        track_recs.push_back(std::move(n));
        // pose holds: same (lifetime, descriptor, asset, bone) with an identical matrix + root in the older submission
        std::unordered_map<uint64_t,const Batch*> old_bones;
        const auto bone_key=[](const Batch& b){return b.lifetime*1000003ull^(uint64_t(b.descriptor)<<20)^(uint64_t(b.asset)<<4)^b.bone;};
        for(const auto& b:old_frame.batches)if(b.kind==Skeletal || b.kind==Rigid)old_bones.emplace(bone_key(b),&b);
        uint32_t ss=0,st=0;uint64_t gs=0,gt=0;std::unordered_set<uint64_t> done;
        for(const auto& b:new_frame.batches) {
            if(!track_tracked(b) || !done.insert(bone_key(b)).second)continue;
            const auto o=old_bones.find(bone_key(b));if(o==old_bones.end())continue;
            const bool same=!std::memcmp(o->second->matrix,b.matrix,sizeof b.matrix) && !std::memcmp(o->second->local,b.local,sizeof b.local);
            if(b.descriptor==0x800EC1E0u){++st;ss+=same;} else {++gt;gs+=same;}
        }
        track_recs.push_back(TrackRec{'H',gs,new_frame.serial,gt,0,ss,st,{},{}});
    }
    TrackRec r{'P',now,old_frame.serial,new_frame.serial,result.alpha,uint32_t(ok),0,{},{}};
    if(ok)collect(false,r.v);
    track_recs.push_back(std::move(r));
}
void gadget_diag(const Frame& old_frame,const Frame& new_frame,const GeometrySamples& result,bool ok) {
    if(!gadget_diag_on.load(std::memory_order_relaxed))return;
    gadget_track(old_frame,new_frame,result,ok);
    if(!ok || !(result.alpha>.4 && result.alpha<.6))return;
    char path[512];{std::lock_guard<std::mutex> lock(gadget_dump_mutex);std::memcpy(path,gadget_dump_path,sizeof path);gadget_dump_path[0]=0;}
    ++gd_pairs;
    const Batch* a=camera_reference(old_frame),*b=camera_reference(new_frame);
    VertexMap om,nm;if(a && b){om=vertex_map(old_frame,*a);nm=vertex_map(new_frame,*b);}
    std::unordered_map<uint64_t,const Batch*> nsrc;for(const auto& batch:new_frame.batches)nsrc.emplace(batch.source,&batch);
    // Why a sourced corner got no sample: 0 no batch in this frame, 1 subdivision (derived) failed, 2 skeletal not
    // in the camera domain, 3 rigid not in the domain, 4 world/typed/terrain, 5 ambiguous key, 6 not admitted
    // (camera/lens/projection differ or invalid presentation), 7 admitted but no object (pose/lens refused).
    const auto why=[&](uint64_t token)->unsigned {
        const auto f=nsrc.find(token&~uint64_t(3));if(f==nsrc.end())return 0;
        const Batch& x=*f->second;
        if(x.kind==Subdivision)return 1;
        if((x.kind==Skeletal || x.kind==Rigid) && x.root_domain!=1 && !admitted_source(x,interp_own_pose.load(std::memory_order_relaxed)))return x.kind==Skeletal?2:3;
        const auto k=nm.find(vertex_key(x,unsigned(token&3)));
        if(k==nm.end())return 6;
        if(k->second.ambiguous)return 5;
        return x.kind==Skeletal || x.kind==Rigid ? 7 : 4;
    };
    // 1. triangle classes, as build_geometry_draws decides them.
    std::unordered_set<uint64_t> ambiguous_tokens;
    struct NativeObj {unsigned n=0,op=0;int x0=1<<20,y0=1<<20,x1=-(1<<20),y1=-(1<<20);uint64_t lifetime=0;uint32_t owner=0;};
    std::map<std::tuple<uint32_t,uint32_t,uint32_t,uint32_t>,NativeObj> native_objs;
    struct Group {unsigned op=0,texpage=0,clut=0,cls[5]{},why[8]{};int x0=1<<20,y0=1<<20,x1=-(1<<20),y1=-(1<<20);};
    std::map<std::tuple<unsigned,unsigned,unsigned>,Group> groups;
    for(const Packet& p:new_frame.packets) {
        const uint32_t* w=new_frame.commands.data()+p.first;const unsigned op=w[0]>>24;
        if((op&0xE0u)!=0x20u)continue;
        const bool texture=(op&4)!=0,shaded=(op&16)!=0;
        const unsigned n=(op&8)?4:3,stride=1+unsigned(texture)+unsigned(shaded);
        if(p.words!=n*stride+unsigned(!shaded))continue;
        const unsigned idx[2][3]={{0,1,2},{1,2,3}};
        bool src=false;for(unsigned j=0;j<n;++j)if(p.source[j] && !(p.source[j]&ReprojectToken))src=true;
        Group* g=nullptr;
        if(path[0]) {
            const unsigned texpage=texture?(w[2+stride]>>16)&0xFFFFu:0,clut=texture?w[2]>>16:0;
            g=&groups[std::make_tuple(op&~3u,texpage,clut)];g->op=op&~3u;g->texpage=texpage;g->clut=clut;
            for(unsigned j=0;j<n;++j) {const uint32_t xy=w[1+j*stride];const int x=(int32_t(xy&2047)^1024)-1024,y=(int32_t((xy>>16)&2047)^1024)-1024;
                g->x0=std::min(g->x0,x);g->y0=std::min(g->y0,y);g->x1=std::max(g->x1,x);g->y1=std::max(g->y1,y);}
        }
        for(unsigned t=0;t<(n==4?2u:1u);++t) {
            unsigned cls;
            if(p.ui)cls=4;
            else {
                bool all=true,interp=true;
                unsigned reason=0;
                for(unsigned k=0;k<3 && all;++k) {const uint64_t tok=p.source[idx[t][k]];const auto f=result.vertices.find(tok);
                    if(f==result.vertices.end()){all=false;if(tok){reason=why(tok);
                        if(path[0]){const auto nb=nsrc.find(tok&~uint64_t(3));if(nb!=nsrc.end()){const Batch& x=*nb->second;
                            auto& r=native_objs[std::make_tuple(x.kind,x.descriptor,x.asset,x.root_domain)];++r.n;
                            for(unsigned q=0;q<n;++q){const uint32_t xy=w[1+q*stride];const int px=(int32_t(xy&2047)^1024)-1024,py=(int32_t((xy>>16)&2047)^1024)-1024;
                                r.x0=std::min(r.x0,px);r.y0=std::min(r.y0,py);r.x1=std::max(r.x1,px);r.y1=std::max(r.y1,py);}
                            r.op=op&~3u;r.lifetime=x.lifetime;r.owner=x.owner;}}}}else if(!f->second.interpolated)interp=false;}
                cls=all?(interp?0:1):(src?2:3);
                if(cls==2 && g)++g->why[reason];
                if(cls==2 && path[0] && reason==5)for(unsigned k=0;k<3;++k) {
                    const uint64_t tok=p.source[idx[t][k]];const auto f=nsrc.find(tok&~uint64_t(3));
                    if(f!=nsrc.end() && !result.vertices.count(tok))ambiguous_tokens.insert(tok);
                }
            }
            ++gd_tri[cls];if(g)++g->cls[cls];
        }
    }
    // 2. skeletal vertices: bone turn between the updates and the chord error of the linear root-space blend.
    struct Obj {uint32_t descriptor=0,asset=0,owner=0,n=0,paired=0,over1=0;double turn=0,sum=0,max=0;int x0=1<<20,y0=1<<20,x1=-(1<<20),y1=-(1<<20);};
    std::map<std::tuple<uint32_t,uint32_t>,Obj> objs;
    PsxPresentationCamera oc{},nc{};double oi[9]={1,0,0,0,1,0,0,0,1},ni[9]={1,0,0,0,1,0,0,0,1};
    if(a && b && frame_camera(*a,oc) && frame_camera(*b,nc)) {
        if(oc.flags!=nc.flags){oc={};nc={};frame_camera(*a,oc,true);frame_camera(*b,nc,true);}
        if((oc.flags && !inverse_linear(oc.view_linear,oi)) || (nc.flags && !inverse_linear(nc.view_linear,ni)))return;
        PsxPresentationPose cam;gd_slerp(oc.pose,nc.pose,.5,cam);
        for(const auto& e:nm) {
            const Batch& nb=*e.second.batch;
            if(nb.kind!=Skeletal || nb.root_domain!=1 || e.second.ambiguous)continue;
            Obj& o=objs[std::make_tuple(nb.descriptor&0x1FFFFFFFu,nb.asset)];o.descriptor=nb.descriptor;o.asset=nb.asset;o.owner=nb.owner;++o.n;++gd_skel;
            {const uint32_t xy=nb.native_xy[e.second.corner];const int x=int16_t(xy),y=int16_t(xy>>16);
                o.x0=std::min(o.x0,x);o.y0=std::min(o.y0,y);o.x1=std::max(o.x1,x);o.y1=std::max(o.y1,y);}
            const auto f=om.find(e.first);
            if(f==om.end() || f->second.ambiguous)continue;
            const Batch& ob=*f->second.batch;
            double ol[3],nl[3];
            if(!camera_lens(ob,ol) || !camera_lens(nb,nl))continue;
            const unsigned oc_=f->second.corner,nc_=e.second.corner;
            const double oin[3]={double(int16_t(ob.input[oc_*2])),double(int16_t(ob.input[oc_*2]>>16)),double(int16_t(ob.input[oc_*2+1]))};
            const double nin[3]={double(int16_t(nb.input[nc_*2])),double(int16_t(nb.input[nc_*2]>>16)),double(int16_t(nb.input[nc_*2+1]))};
            double w0[3],w1[3];PsxPresentationPose r0,r1,b0,b1;
            if(!batch_world_point(ob,oc,oi,ol,oin,w0) || !batch_world_point(nb,nc,ni,nl,nin,w1) ||
                !matrix_pose(ob.world_root,false,r0) || !matrix_pose(nb.world_root,false,r1) ||
                !bone_world_pose(ob,oc,oi,ol,b0) || !bone_world_pose(nb,nc,ni,nl,b1))continue;
            ++o.paired;
            const double turn=gd_turn_angle(r0,b0,r1,b1)*57.29578;o.turn=std::max(o.turn,turn);
            if(turn>30)++gd_turn[0];if(turn>60)++gd_turn[1];if(turn>90)++gd_turn[2];
            const auto mid=[&](const PsxPresentationPose& p0,const PsxPresentationPose& p1,double out[3]) {
                double l0[3],l1[3],l[3];PsxPresentationPose p;
                psx_presentation_pose_point(&p0,w0,1,l0);psx_presentation_pose_point(&p1,w1,1,l1);
                for(unsigned k=0;k<3;++k)l[k]=(l0[k]+l1[k])*.5;
                gd_slerp(p0,p1,.5,p);psx_presentation_pose_point(&p,l,0,out);
            };
            double lin[3],bone[3],vl[3],vb[3];mid(r0,r1,lin);mid(b0,b1,bone);
            psx_presentation_pose_point(&cam,lin,1,vl);psx_presentation_pose_point(&cam,bone,1,vb);
            if(!(vl[2]>1) || !(vb[2]>1))continue;
            const double px=std::hypot(nc.focal_x*(vl[0]/vl[2]-vb[0]/vb[2]),nc.focal_y*(vl[1]/vl[2]-vb[1]/vb[2]));
            o.sum+=px;o.max=std::max(o.max,px);if(px>1)++o.over1;
            ++gd_chord_n;gd_chord_sum+=uint64_t(px*1000);if(px>1)++gd_chord1;if(px>4)++gd_chord4;
            for(uint64_t m=gd_chord_max.load();uint64_t(px*1000)>m && !gd_chord_max.compare_exchange_weak(m,uint64_t(px*1000)););
        }
    }
    if(path[0])
        if(FILE* out=std::fopen(path,"wb")) {
            std::fprintf(out,"{\"serial\":%llu,\"phase\":%u,\"bone_pose\":%d}\n",(unsigned long long)new_frame.serial,new_frame.phase,int(interp_bone_pose.load()));
            for(const auto& e:groups) {const Group& g=e.second;
                std::fprintf(out,"{\"op\":\"%02X\",\"texpage\":\"%04X\",\"clut\":\"%04X\",\"interp\":%u,\"snap\":%u,\"native_src\":%u,\"native_unk\":%u,\"ui\":%u,\"why\":[%u,%u,%u,%u,%u,%u,%u,%u],\"bbox\":[%d,%d,%d,%d]}\n",
                    g.op,g.texpage,g.clut,g.cls[0],g.cls[1],g.cls[2],g.cls[3],g.cls[4],g.why[0],g.why[1],g.why[2],g.why[3],g.why[4],g.why[5],g.why[6],g.why[7],g.x0,g.y0,g.x1,g.y1);}
            // Ambiguous vertex keys: every batch of the frame with that key, and what differs from the first.
            std::map<VertexKey,std::vector<std::pair<const Batch*,unsigned>>> byKey;
            for(const auto& x:new_frame.batches)if(admitted_source(x,interp_own_pose.load(std::memory_order_relaxed)))
                for(unsigned i=0;i<x.vertex_count;++i)if(x.presentation_valid&(1u<<i))byKey[vertex_key(x,i)].push_back({&x,i});
            std::unordered_set<uint64_t> drawn;for(const Packet& p:new_frame.packets)for(uint64_t t:p.source)if(t)drawn.insert(t);
            struct AmbRow {unsigned v[10]{};double dt=0;unsigned& operator[](unsigned i){return v[i];}};
            std::map<std::tuple<uint32_t,uint32_t,uint32_t,uint32_t>,AmbRow> amb; // kind,descriptor,asset,owner -> keys, batches, differ matrix/root/input, lifetime0
            for(uint64_t tok:ambiguous_tokens) {
                const Batch& x=*nsrc.at(tok&~uint64_t(3));const auto& list=byKey[vertex_key(x,unsigned(tok&3))];
                auto& r=amb[std::make_tuple(x.kind,x.descriptor,x.asset,x.owner)];++r[0];r[1]+=unsigned(list.size());
                for(const auto& e:list) {const Batch& y=*e.first;
                    if(std::memcmp(x.matrix,y.matrix,sizeof x.matrix))++r[2];
                    if(std::memcmp(x.world_root,y.world_root,sizeof x.world_root))++r[3];
                    if(x.input[(tok&3)*2]!=y.input[e.second*2] || x.input[(tok&3)*2+1]!=y.input[e.second*2+1])++r[4];
                    if(!y.lifetime)++r[5];}
                unsigned refs=0,which=0;for(unsigned i=0;i<list.size();++i)if(drawn.count(list[i].first->source+list[i].second)){++refs;which|=1u<<std::min(i,3u);}
                ++r[6+std::min(refs,2u)];if(which==1)++r[9];
                if(list.size()>=2) {double d=0;for(unsigned i=5;i<8;++i){const double q=double(int32_t(list[1].first->matrix[i]))-int32_t(list[0].first->matrix[i]);d+=q*q;}r.dt+=std::sqrt(d);}
            }
            for(const auto& e:amb)std::fprintf(out,"{\"ambiguous\":\"kind%u %08X/%08X owner %08X\",\"keys\":%u,\"batches\":%u,\"differ_matrix\":%u,\"differ_root\":%u,\"differ_input\":%u,\"lifetime0\":%u,\"drawn0\":%u,\"drawn1\":%u,\"drawn2\":%u,\"first_only\":%u,\"mean_dt\":%.1f}\n",
                std::get<0>(e.first),std::get<1>(e.first),std::get<2>(e.first),std::get<3>(e.first),e.second.v[0],e.second.v[1],e.second.v[2],e.second.v[3],e.second.v[4],e.second.v[5],e.second.v[6],e.second.v[7],e.second.v[8],e.second.v[9],e.second.v[0]?e.second.dt/e.second.v[0]:0.0);
            for(const auto& e:native_objs)std::fprintf(out,"{\"native_obj\":\"kind%u %08X/%08X rd%u\",\"tris\":%u,\"op\":\"%02X\",\"bbox\":[%d,%d,%d,%d],\"lifetime\":%llu,\"owner\":\"%08X\"}\n",
                std::get<0>(e.first),std::get<1>(e.first),std::get<2>(e.first),std::get<3>(e.first),e.second.n,e.second.op,e.second.x0,e.second.y0,e.second.x1,e.second.y1,(unsigned long long)e.second.lifetime,e.second.owner);
            for(const auto& e:objs) {const Obj& o=e.second;
                std::fprintf(out,"{\"obj\":\"%08X/%08X\",\"owner\":\"%08X\",\"verts\":%u,\"paired\":%u,\"turn_max\":%.1f,\"chord_mean\":%.2f,\"chord_max\":%.2f,\"chord_over1\":%u,\"bbox\":[%d,%d,%d,%d]}\n",
                    o.descriptor,o.asset,o.owner,o.n,o.paired,o.turn,o.paired?o.sum/o.paired:0.0,o.max,o.over1,o.x0,o.y0,o.x1,o.y1);}
            std::fclose(out);
        }
    static uint64_t win_ms=0;const uint64_t now_ms=SDL_GetTicks();
    if(!win_ms)win_ms=now_ms;
    if(now_ms-win_ms>=5000) {
        const uint64_t cn=gd_chord_n.exchange(0),cs=gd_chord_sum.exchange(0);
        std::fprintf(stderr,"[gadget-diag] t=%.1fs pairs=%llu tri interp=%llu snap=%llu native_src=%llu native_unk=%llu ui=%llu | skel=%llu turn>30=%llu >60=%llu >90=%llu | chord n=%llu mean=%.2f max=%.2f >1px=%llu >4px=%llu | bone_pose=%d used=%llu fail=%llu%c",
            now_ms/1000.0,(unsigned long long)gd_pairs.exchange(0),(unsigned long long)gd_tri[0].exchange(0),(unsigned long long)gd_tri[1].exchange(0),(unsigned long long)gd_tri[2].exchange(0),
            (unsigned long long)gd_tri[3].exchange(0),(unsigned long long)gd_tri[4].exchange(0),(unsigned long long)gd_skel.exchange(0),(unsigned long long)gd_turn[0].exchange(0),
            (unsigned long long)gd_turn[1].exchange(0),(unsigned long long)gd_turn[2].exchange(0),(unsigned long long)cn,cn?cs/1000.0/cn:0.0,gd_chord_max.exchange(0)/1000.0,
            (unsigned long long)gd_chord1.exchange(0),(unsigned long long)gd_chord4.exchange(0),int(interp_bone_pose.load()),
            (unsigned long long)bone_pose_used.exchange(0),(unsigned long long)bone_pose_fail.exchange(0),10);
        std::fflush(stderr);win_ms=now_ms;
    }
}
int gadget_command(const char* args,char* reply,int cap) {
    if(args && !std::strncmp(args,"track ",6)) {
        char* end=nullptr;const double secs=std::strtod(args+6,&end);
        if(!end || *end!=' ' || !(secs>0 && secs<120)) {std::snprintf(reply,size_t(cap),"{\"error\":\"usage: track <seconds> <path> [all]\"}");return 0;}
        std::lock_guard<std::mutex> lock(track_mutex);
        std::snprintf(track_path,sizeof track_path,"%s",end+1);
        char* sp=std::strstr(track_path," all");track_all=sp!=nullptr;if(sp)*sp=0;
        sp=std::strstr(track_path," gouraud");track_gouraud=sp!=nullptr;if(sp)*sp=0;
        sp=std::strstr(track_path," tp=");track_tp=sp?uint32_t(std::strtoul(sp+4,nullptr,16)):0;if(sp)*sp=0;
        track_recs.clear();track_last_new=0;track_until=interp_now_ns()+uint64_t(secs*1e9);
        std::snprintf(reply,size_t(cap),"{\"tracking\":true}");return 1;
    }
    if(!args || std::strncmp(args,"dump ",5)) {std::snprintf(reply,size_t(cap),"{\"error\":\"usage: dump <path>\"}");return 0;}
    {std::lock_guard<std::mutex> lock(gadget_dump_mutex);std::snprintf(gadget_dump_path,sizeof gadget_dump_path,"%s",args+5);}
    std::snprintf(reply,size_t(cap),"{\"queued\":true}");return 1;
}
int interp_bone_pose_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_bone_pose,"bone-pose sampling of skeletal vertices",v,m,c);}
int interp_own_pose_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_own_pose,"own-matrix pose for skeletal/rigid projections outside the camera composition",v,m,c);}
int interp_drawn_key_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_drawn_key,"drawn projection wins a vertex-key conflict",v,m,c);}
struct GadgetInit {GadgetInit() {
    const char* b=std::getenv("PSX_X_INTERP_BONE_POSE");interp_bone_pose=b && *b && std::strcmp(b,"0")!=0;
    std::fprintf(stderr,"[interp] PSX_X_INTERP_BONE_POSE %s (skeletal vertices follow their bone's rotation between updates; live key PSX_X_INTERP_BONE_POSE=0|1)%c",interp_bone_pose.load()?"ON":"OFF",10);
    std::fflush(stderr);
    psx_live_register("PSX_X_INTERP_BONE_POSE",interp_bone_pose_live);
    const char* k=std::getenv("PSX_X_INTERP_DRAWN_KEY");interp_drawn_key=k && *k && std::strcmp(k,"0")!=0;
    std::fprintf(stderr,"[interp] PSX_X_INTERP_DRAWN_KEY %s (a vertex projected twice in one submission is sampled from the projection the display list draws; live key PSX_X_INTERP_DRAWN_KEY=0|1)%c",interp_drawn_key.load()?"ON":"OFF",10);
    std::fflush(stderr);
    psx_live_register("PSX_X_INTERP_DRAWN_KEY",interp_drawn_key_live);
    const char* o=std::getenv("PSX_X_INTERP_OWN_POSE");interp_own_pose=o && *o && std::strcmp(o,"0")!=0;
    std::fprintf(stderr,"[interp] PSX_X_INTERP_OWN_POSE %s (skeletal/rigid models outside the camera composition, e.g. the held gadget, sampled from their own matrix; live key PSX_X_INTERP_OWN_POSE=0|1)%c",interp_own_pose.load()?"ON":"OFF",10);
    std::fflush(stderr);
    psx_live_register("PSX_X_INTERP_OWN_POSE",interp_own_pose_live);
    const char* d=std::getenv("PSX_X_GADGET_DIAG");gadget_diag_on=d && *d=='1';
    if(gadget_diag_on.load()){psx_mod_register_command("ape.gadget",gadget_command);trail_capture_diag=true;}
}} gadget_init;
// ---- Unlocked Frames defaults from the launcher feature (ape_unlocked_defaults.h) ----
// Geometry Interpolation ON (mods/state.toml) -> the 36 smoothness switches default ON and the
// feature's frame_rate option picks the Vulkan present rate; a switch already set in the
// environment keeps its value. Runs from the session-reset callback, which the framework calls
// for every registered plugin at the start of each plugin activation round (and the activation
// callback, same function, idempotent): the plan is
// committed by then and nothing read lazily (Vulkan, audio bridge) has started yet. Switches
// read at static init (INTERP_*) are pushed through their live key; LINES/WATER_BIND have none.
// Applied once per process: changing the feature or rate takes effect on the next start.
#include "ape_unlocked_defaults.h"
extern "C" int psx_live_apply(const char* key,const char* value,char* msg,size_t msg_cap);
namespace unlocked_defaults {
constexpr const char* Package="ape.enhancement.geometry-interpolation";
constexpr const char* Feature="geometry-interpolation";
bool applied=false;int logged=-1; // logged: last feature state printed (-1 none)
void set_env(const char* key,const char* value) {
#ifdef _WIN32
    _putenv_s(key,value);
#else
    setenv(key,value,1);
#endif
}
void session_start() {
    const bool on=psx_mod_feature_active(Package,Feature)!=0;
    if(applied || (!on && logged==0))return;
    if(!on) {
        std::fprintf(stderr,"[unlocked-mod] Geometry Interpolation feature OFF: no Unlocked Frames switches from the mod (0 from mod, env only)\n");
        std::fflush(stderr);logged=0;return;
    }
    char value[32]="";
    const bool chosen=psx_mod_option_value(Package,Feature,"frame_rate",value,sizeof value)!=0;
    const ape_unlocked::Rate rate=ape_unlocked::parse_rate(chosen ? value : nullptr);
    const ape_unlocked::Plan plan=ape_unlocked::make_plan(true,rate,[](const char* k) {return std::getenv(k);});
    int live_missing=0,live_pushed=0;
    for(int i=0;i<plan.count;++i) {
        const ape_unlocked::Entry& e=plan.entries[i];
        if(e.from_env)continue;
        set_env(e.key,e.value);
        if(!e.static_init)continue;
        if(!std::strcmp(e.key,"PSX_X_INTERP_LINES")) {interp_lines=true;continue;}
        if(!std::strcmp(e.key,"PSX_X_INTERP_WATER_BIND")) {interp_water_bind=true;continue;}
        if(psx_live_apply(e.key,e.value,nullptr,0)==0)++live_pushed;
        else {
            ++live_missing;std::fprintf(stderr,"[unlocked-mod] WARNING: %s has no live key: stays at its boot value\n",e.key);
        }
    }
    char env_keys[1024]="";size_t env_len=0;
    for(int i=0;i<plan.count;++i)if(plan.entries[i].from_env && env_len<sizeof env_keys) {
        const char* v=std::getenv(plan.entries[i].key);
        const int n=std::snprintf(env_keys+env_len,sizeof env_keys-env_len,"%s%s=%s",env_len?" ":"",plan.entries[i].key,v?v:"");
        if(n>0)env_len+=size_t(n);
    }
    std::fprintf(stderr,"[unlocked-mod] Geometry Interpolation feature ON, frame rate %s%s (%s): %d switches from mod (%d set through live keys), %d from env%s%s%s\n",
        ape_unlocked::rate_name(rate),chosen?"":" (option unset: default)",
        rate==ape_unlocked::Rate::Sixty ? "60 FPS, no unlocked present thread" :
        rate==ape_unlocked::Rate::Half ? "PSX_X_VK_UNLOCKED_THREAD=1 DIV=2" : "PSX_X_VK_UNLOCKED_THREAD=1 DIV=1",
        plan.from_mod,live_pushed,plan.from_env,env_keys[0]?" [env wins: ":"",env_keys,env_keys[0]?"]":"");
    if(live_missing)std::fprintf(stderr,"[unlocked-mod] %d static switch(es) could not be pushed live\n",live_missing);
    std::fflush(stderr);
    applied=true;logged=1;
}
} // namespace unlocked_defaults
// Declared as its own [[plugin]] of the feature (manifest). Activation = the feature is ON; the session
// reset runs for every registered plugin first, which is where an OFF feature gets its log line.
PSX_MOD_CONSTRUCTOR(ape_register_unlocked_defaults) {
    psx_mod_register_activation_plugin("ape.presentation.unlocked-defaults",unlocked_defaults::session_start);
    psx_mod_register_session_reset_plugin("ape.presentation.unlocked-defaults",unlocked_defaults::session_start);
}
