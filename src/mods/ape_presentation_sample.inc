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
        if(!psx_presentation_pose_from_matrix(&world_to_view,linear,translation,1)) {++camera_outcomes[5];return false;}
        const double origin[3]={0,0,0};
        if(!psx_presentation_pose_point(&world_to_view,origin,1,camera.pose.position)) {++camera_outcomes[5];return false;}
        ++camera_outcomes[3];
        camera.pose.rotation[0]=world_to_view.rotation[0];
        for(unsigned i=1;i<4;++i)camera.pose.rotation[i]=-world_to_view.rotation[i];
        for(unsigned i=0;i<3;++i)camera.pose.scale[i]=1;
    }
    camera.focal_x=ref.presentation[0].focal_x*lens[0];
    camera.focal_y=ref.presentation[0].focal_y*lens[1];
    camera.center_x=ref.presentation[0].center_x;
    camera.center_y=ref.presentation[0].center_y;
    camera.near_z=ref.presentation[0].near_z;
    return camera.focal_x>0;
}
using VertexKey=std::tuple<uint64_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t>;
struct VertexRef { const Batch* batch=nullptr;unsigned corner=0;bool ambiguous=false; };
using VertexMap=std::map<VertexKey,VertexRef>;
VertexKey vertex_key(const Batch& b,unsigned corner) {
    return {b.lifetime,b.descriptor&0x1FFFFFFFu,b.asset,b.bone,b.source_vertex[corner],b.kind};
}
VertexMap vertex_map(const Frame& f,const Batch& ref) {
    VertexMap result;
    for(const auto& b:f.batches) {
        if(b.kind==Subdivision || ((b.kind==Skeletal || b.kind==Rigid) && b.root_domain!=1) ||
            std::memcmp(b.lens,ref.lens,sizeof b.lens) ||
            std::memcmp(b.camera,ref.camera,sizeof b.camera) || std::memcmp(b.projection,ref.projection,sizeof b.projection))continue;
        for(unsigned i=0;i<b.vertex_count;++i) {
            if(!(b.presentation_valid&(1u<<i)))continue;
            const auto key=vertex_key(b,i);const auto found=result.find(key);
            if(found==result.end())result.emplace(key,VertexRef{&b,i,false});
            else {
                const auto& other=*found->second.batch;const unsigned c=found->second.corner;
                if(std::memcmp(b.matrix,other.matrix,sizeof b.matrix) ||
                    std::memcmp(b.world_root,other.world_root,sizeof b.world_root) ||
                    b.input[i*2]!=other.input[c*2] || b.input[i*2+1]!=other.input[c*2+1])found->second.ambiguous=true;
            }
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
    if(b.root_domain) {
        if(!matrix_pose(b.world_root,false,object.pose))return false;
    } else object.flags|=PSX_PRESENTATION_NATIVE;
    if(!b.lifetime)object.flags|=PSX_PRESENTATION_NATIVE;
    const int16_t input[3]={int16_t(b.input[corner*2]),int16_t(b.input[corner*2]>>16),int16_t(b.input[corner*2+1])};
    double view[3],world[3],local[3],lens[3];
    if(!camera_lens(b,lens))return false;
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
    if(!psx_presentation_pose_point(&camera.pose,calibrated,0,world) ||
        !psx_presentation_pose_point(&object.pose,world,1,local))return false;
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
    for(const auto& batch:new_frame.batches)if(batch.kind!=Subdivision &&
        !((batch.kind==Skeletal || batch.kind==Rigid) && batch.root_domain!=1))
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
    struct Lens3 {double v[3];};std::vector<Lens3> batch_lens;
    bool matches(const Frame& f) const {
        return frame==&f && serial==f.serial && epoch==f.epoch && batch_count==f.batches.size() && packet_count==f.packets.size();
    }
};
FastFrame fast_frames[3];
uint64_t fast_clock=0;
void fast_frame_build(FastFrame& w,const Frame& f) {
    w.frame=&f;w.serial=f.serial;w.epoch=f.epoch;w.batch_count=f.batches.size();w.packet_count=f.packets.size();
    w.ref=nullptr;w.sources.clear();w.keys.clear();w.refs.clear();w.emits.clear();w.derived_tokens.clear();
    w.objects_valid=false;w.objects.clear();
    w.batch_state.assign(f.batches.size(),0);w.batch_pose.resize(f.batches.size());w.batch_lens.resize(f.batches.size());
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
    std::vector<Entry> entries;
    for(const auto& b:f.batches) {
        if(b.kind==Subdivision || ((b.kind==Skeletal || b.kind==Rigid) && b.root_domain!=1) ||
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
        if(!i || entries[i-1].key<entries[i].key) {
            w.keys.push_back(entries[i].key);w.refs.push_back(VertexRef{e.batch,e.corner,false});
        } else {
            VertexRef& first=w.refs.back();
            const Batch& b=*e.batch;const Batch& other=*first.batch;const unsigned c=first.corner,k=e.corner;
            if(std::memcmp(b.matrix,other.matrix,sizeof b.matrix) ||
                std::memcmp(b.world_root,other.world_root,sizeof b.world_root) ||
                b.input[k*2]!=other.input[c*2] || b.input[k*2+1]!=other.input[c*2+1])first.ambiguous=true;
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
    if(b.root_domain) {
        if(!(state&1)) {
            PsxPresentationPose pose=object.pose;
            state|=1|(matrix_pose(b.world_root,false,pose)?2:0);w.batch_pose[index]=pose;
        }
        if(!(state&2))return false;
        object.pose=w.batch_pose[index];
    } else object.flags|=PSX_PRESENTATION_NATIVE;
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
    if(!psx_presentation_pose_point(&camera.pose,calibrated,0,world) ||
        !psx_presentation_pose_point(&object.pose,world,1,local))return false;
    vertex={};for(unsigned k=0;k<3;++k)vertex.position[k]=local[k];vertex.rgba=0xFFFFFFFFu;
    object.vertex_count=3;return true;
}
void fast_objects(FastFrame& w,const PsxPresentationCamera& camera,const double inverse[9]) {
    if(w.objects_valid && same_camera(w.objects_camera,w.objects_inverse,camera,inverse))return;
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
void fast_pair_build(FastPair& p,const Frame& old_frame,const Frame& new_frame) {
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
    const bool old_cached=of.objects_valid && same_camera(of.objects_camera,of.objects_inverse,old_camera,old_inverse);
    p.identity.assign(nf.keys.size(),0);
    uint32_t next=1;size_t j=0;
    for(size_t slot=0;slot<nf.keys.size();++slot) {
        const FastObject& made=nf.objects[slot];
        if(!made.ok)continue;
        PsxPresentationObject object=made.object;object.identity=next;
        PsxPresentationVertex vertices[3]={made.vertex,made.vertex,made.vertex};object.vertices=vertices;
        if(!psx_presentation_scene_append(new_scene,&object))return fail("new source object ingestion failed");
        p.identity[slot]=next++;
        const VertexKey& key=nf.keys[slot];
        while(j<of.keys.size() && of.keys[j]<key)++j;
        if(j<of.keys.size() && !(key<of.keys[j]) && !(object.flags&PSX_PRESENTATION_NATIVE)) {
            bool ok;
            if(old_cached) {
                ok=of.objects[j].ok;
                if(ok) {object=of.objects[j].object;vertices[0]=vertices[1]=vertices[2]=of.objects[j].vertex;}
            } else ok=source_object(of.refs[j],old_camera,old_inverse,object.identity,object,vertices);
            if(ok) {
                object.identity=p.identity[slot];object.vertices=vertices;
                if(!psx_presentation_scene_append(old_scene,&object))return fail("old source object ingestion failed");
            }
        }
    }
    if(next==1 || !psx_presentation_scene_seal(old_scene) || !psx_presentation_scene_seal(new_scene))return fail("no qualified sealed objects");
    p.objects=next-1;p.b=b;p.frame=&nf;
    p.reproject_ok=true;p.new_camera=new_camera;std::memcpy(p.new_inverse,new_inverse,sizeof p.new_inverse);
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
        if(interp_billboard.load(std::memory_order_relaxed) && n==4 && texture && !shaded) {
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
bool geometry_samples(const Frame& old_frame,const Frame& new_frame,double alpha,GeometrySamples& result) {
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
    if(ok && (interp_reproject.load(std::memory_order_relaxed) || interp_billboard.load(std::memory_order_relaxed)))reproject_unknown(new_frame,fast_pair,result);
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
int interp_polylines_live(const char* v,char* m,size_t c) {return interp_flag_live(interp_polylines,"polylines as native segments",v,m,c);}
struct InterpTagsInit {
    InterpTagsInit() {
        const char* b=std::getenv("PSX_X_INTERP_BILLBOARD");interp_billboard=b && *b && std::strcmp(b,"0")!=0;
        std::fprintf(stderr,"[interp] PSX_X_INTERP_BILLBOARD %s (screen-space water rings re-projected at their centre depth; live key PSX_X_INTERP_BILLBOARD=0|1)%c",interp_billboard.load()?"ON":"OFF",10);
        std::fflush(stderr);
        psx_live_register("PSX_X_INTERP_BILLBOARD",interp_billboard_live);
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
