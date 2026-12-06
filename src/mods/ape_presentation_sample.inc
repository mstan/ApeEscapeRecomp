// Explicit source vertices -> independent camera/object poses -> sampled view
// vertices. This qualification adapter uses a retained pair of submissions;
// cadence and effective widescreen/FOV projection are separate pending gates.
struct GeometrySamples {
    std::unordered_map<uint64_t,PsxPresentationSample> vertices;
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
bool geometry_samples(const Frame& old_frame,const Frame& new_frame,double alpha,GeometrySamples& result) {
    const auto fail=[&](const char* reason) {result.error=reason;return false;};
    const Batch* a=camera_reference(old_frame),*b=camera_reference(new_frame);
    if(!a || !b)return fail("missing original world-camera composition binding");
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
        if(std::sqrt(distance)>1536 || turn>0.7854)return fail("camera cut");
    }
    double old_inverse[9]={1,0,0,0,1,0,0,0,1},new_inverse[9]={1,0,0,0,1,0,0,0,1};
    if((old_camera.flags && !inverse_linear(old_camera.view_linear,old_inverse)) ||
        (new_camera.flags && !inverse_linear(new_camera.view_linear,new_inverse)))return fail("singular camera view adjustment");
    const auto old_vertices=vertex_map(old_frame,*a),new_vertices=vertex_map(new_frame,*b);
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
    if(!psx_presentation_scene_sample(old_scene.get(),new_scene.get(),alpha,&result.camera,samples.data(),uint32_t(samples.size())))return fail("geometry sample failed");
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
    result.alpha=alpha;return !result.vertices.empty();
}
// PSX_X_INTERP_LINES: one GP0 single line (0x40-0x47 mono, 0x50-0x57 shaded)
// as the same 1-native-pixel quad as the Vulkan line path (line_quad). Endpoints
// with GTE sources are sampled like polygon corners (near-plane clipped); others
// stay at the newer frame's native position. false = whole frame fails.
bool append_interp_line(const Frame& f,const GeometrySamples* geometry,const GpuDrawingEnvironment& env,
    const Packet& p,const uint32_t* w,float color5,std::vector<PsxPresentationTriangle>& triangles,
    std::vector<PsxPresentationMaterial>& materials,uint32_t& sampled_triangles,const char*& error) {
    const unsigned op=w[0]>>24;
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
