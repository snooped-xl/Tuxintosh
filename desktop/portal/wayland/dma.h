// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QtWaylandCompositor/private/qwaylandcompositor_p.h>
#include <QtWaylandCompositor/private/qwlbuffermanager_p.h>
#include "dmabuf-protocol.h"
#include <vulkan/vulkan.h>
#include <drm_fourcc.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/sysmacros.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/dma-buf.h>
#include <vector>
#include <memory>

#include "../wire.hpp"
#include "../device.hpp"
#include <QRandomGenerator>
namespace apf {
struct Format {
    uint32_t fourcc, pad;
    uint64_t modifier;
};
static_assert(sizeof(Format)==16);
struct Buffer final : QtWayland::ClientBuffer {
    int fd;
    Frame frame;
    Buffer(wl_resource* r,int h,const Frame& src):ClientBuffer(r),fd(h),frame(src){}
    ~Buffer() override{close(fd);}
    QSize size()const override{return {int(frame.w),int(frame.h)};}
    QWaylandSurface::Origin origin()const override{
        return frame.flags&1 ? QWaylandSurface::OriginBottomLeft : QWaylandSurface::OriginTopLeft;
    }
    QWaylandBufferRef::BufferFormatEgl bufferFormatEgl()const override{
        return (frame.format==DRM_FORMAT_ARGB8888 || frame.format==DRM_FORMAT_ABGR8888)
            ? QWaylandBufferRef::BufferFormatEgl_RGBA : QWaylandBufferRef::BufferFormatEgl_RGB;
    }
    QOpenGLTexture* toOpenGlTexture(int)override{return nullptr;}
};

class Dma {
    QtWayland::BufferManager* manager=nullptr;
    wl_global* global=nullptr;
    int socket=-1,table=-1;
    dev_t render{};
    std::vector<Format> formats;
    std::vector<uint16_t> indices;
    struct Pending {
        QWaylandBufferRef buffer;
        QSize size,destination;
        QRectF source;
        bool opaque;
    };
    std::map<std::pair<uint32_t,uint32_t>,Pending> pending;
    struct Params {
        Dma* self;
        int fd=-1;
        bool used=false;
        uint32_t offset=0,stride=0;
        uint64_t modifier=0;
        ~Params(){if(fd>=0)close(fd);}
    };
    static void destroy(wl_client*,wl_resource* r){wl_resource_destroy(r);}
    static inline const struct wl_buffer_interface buf_iface{destroy};
    static Params* params(wl_resource* r){return static_cast<Params*>(wl_resource_get_user_data(r));}
    static Dma* owner(wl_resource* r){return static_cast<Dma*>(wl_resource_get_user_data(r));}
    static void add(wl_client*,wl_resource* r,int fd,uint32_t plane,uint32_t off,uint32_t stride,uint32_t hi,uint32_t lo){
        auto* p=params(r);
        if(p->used || plane!=0 || p->fd>=0){
            close(fd);
            wl_resource_post_error(r,p->used?ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED:
                (plane?ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX:ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET),"single-plane RGB required");
            return;
        }
        p->fd=fd;p->stride=stride;p->offset=off;p->modifier=(uint64_t(hi)<<32)|lo;
    }
    bool supported(uint32_t f,uint64_t m) const {
        for(const auto& item:formats)if(item.fourcc==f && item.modifier==m)return true;
        // Accept implicit/invalid modifier (used by Gecko/EGL/Mesa) when linear
        // is supported; broker.cpp translates DRM_FORMAT_MOD_INVALID to linear.
        if(m==DRM_FORMAT_MOD_INVALID){
            for(const auto& item:formats)if(item.fourcc==f && item.modifier==DRM_FORMAT_MOD_LINEAR)return true;
        }
        return false;
    }
    static void create(wl_client* c,wl_resource* r,uint32_t id,int32_t w,int32_t h,uint32_t fmt,uint32_t flags){
        auto* p=params(r);
        if(p->used){wl_resource_post_error(r,ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,"reused params");return;}
        p->used=true;
        const bool okay=p->fd>=0 && w>0 && w<=4096 && h>0 && h<=4096 && p->stride>=uint32_t(w)*4 &&
            p->stride<=65536 && !(flags&~1u) && p->self->supported(fmt,p->modifier);
        const auto end=okay ? lseek(p->fd,0,SEEK_END) : -1;
        if(end>=0)lseek(p->fd,0,SEEK_SET);
        dma_buf_export_sync_file check{DMA_BUF_SYNC_READ,-1};
        const bool dma=okay && end>0 && uint64_t(end)>=p->offset+uint64_t(p->stride)*(h-1)+uint64_t(w)*4 &&
            ioctl(p->fd,DMA_BUF_IOCTL_EXPORT_SYNC_FILE,&check)==0;
        if(check.fd>=0)close(check.fd);
        if(!dma){
            fprintf(stderr,"dma: rejected %dx%d format=%08x mod=%016lx stride=%u offset=%u flags=%u extent=%ld errno=%d\n",
                    w,h,fmt,p->modifier,p->stride,p->offset,flags,long(end),errno);
            if(id)wl_resource_post_error(r,ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,"incompatible dma-buf");
            else zwp_linux_buffer_params_v1_send_failed(r);
            return;
        }
        auto* resource=wl_resource_create(c,&wl_buffer_interface,1,id);
        if(!resource){wl_client_post_no_memory(c);return;}
        Frame frame{{'D','M','A','2'},0,0,uint32_t(w),uint32_t(h),fmt,p->stride,p->offset,flags,1,p->modifier,0,0};
        auto* object=new Buffer(resource,p->fd,frame);p->fd=-1;
        wl_resource_set_implementation(resource,&buf_iface,object,nullptr);
        p->self->manager->registerBuffer(resource,object);
        if(!id)zwp_linux_buffer_params_v1_send_created(r,resource);
    }
    static void asyncCreate(wl_client* c,wl_resource* r,int32_t w,int32_t h,uint32_t f,uint32_t fl){
        create(c,r,0,w,h,f,fl);
    }
    static void makeParams(wl_client* c,wl_resource* r,uint32_t id){
        // Newer wayland-protocols append a request for version 6. The global stops at
        // version 4, so leave that entry out: it is null where the header has it.
        static const auto iface=[]{
            struct zwp_linux_buffer_params_v1_interface handlers{};
            handlers.destroy=destroy;
            handlers.add=add;
            handlers.create=asyncCreate;
            handlers.create_immed=create;
            return handlers;
        }();
        auto* v=wl_resource_create(c,&zwp_linux_buffer_params_v1_interface,wl_resource_get_version(r),id);
        if(!v){wl_client_post_no_memory(c);return;}
        wl_resource_set_implementation(v,&iface,new Params{owner(r)},[](wl_resource* p){delete params(p);});
    }
    static void feedback(wl_client* c,wl_resource* r,uint32_t id){
        static const struct zwp_linux_dmabuf_feedback_v1_interface iface{destroy};
        auto* f=wl_resource_create(c,&zwp_linux_dmabuf_feedback_v1_interface,wl_resource_get_version(r),id);
        if(!f){wl_client_post_no_memory(c);return;}
        auto* d=owner(r);wl_resource_set_implementation(f,&iface,d,nullptr);
        wl_array dev{sizeof(dev_t),sizeof(dev_t),&d->render};
        wl_array list{d->indices.size()*sizeof(uint16_t),d->indices.size()*sizeof(uint16_t),d->indices.data()};
        zwp_linux_dmabuf_feedback_v1_send_format_table(f,d->table,d->formats.size()*sizeof(Format));
        zwp_linux_dmabuf_feedback_v1_send_main_device(f,&dev);
        zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(f,&dev);
        zwp_linux_dmabuf_feedback_v1_send_tranche_flags(f,0);
        zwp_linux_dmabuf_feedback_v1_send_tranche_formats(f,&list);
        zwp_linux_dmabuf_feedback_v1_send_tranche_done(f);
        zwp_linux_dmabuf_feedback_v1_send_done(f);
    }
    static void surfaceFeedback(wl_client* c,wl_resource* r,uint32_t id,wl_resource*){feedback(c,r,id);}
    static void bind(wl_client* c,void* ptr,uint32_t version,uint32_t id){
        static const struct zwp_linux_dmabuf_v1_interface iface{destroy,makeParams,feedback,surfaceFeedback};
        auto* d=static_cast<Dma*>(ptr);
        auto* r=wl_resource_create(c,&zwp_linux_dmabuf_v1_interface,version,id);
        if(!r){wl_client_post_no_memory(c);return;}
        wl_resource_set_implementation(r,&iface,d,nullptr);
        if(version<=3){
            std::vector<uint32_t> sentFormats;
            for(const auto& f:d->formats){
                if(std::find(sentFormats.begin(),sentFormats.end(),f.fourcc)==sentFormats.end()){
                    sentFormats.push_back(f.fourcc);
                    zwp_linux_dmabuf_v1_send_format(r,f.fourcc);
                }
                if(version==3)
                    zwp_linux_dmabuf_v1_send_modifier(r,f.fourcc,uint32_t(f.modifier>>32),uint32_t(f.modifier));
            }
        }
    }
    void query() {
        VkApplicationInfo info{};info.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO;info.apiVersion=VK_API_VERSION_1_1;
        VkInstanceCreateInfo ci{};ci.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;ci.pApplicationInfo=&info;
        VkInstance instance{};if(vkCreateInstance(&ci,nullptr,&instance)!=VK_SUCCESS)qFatal("dma: Vulkan unavailable");
        uint32_t count=0;
        if(vkEnumeratePhysicalDevices(instance,&count,nullptr)!=VK_SUCCESS || !count || count>128)qFatal("dma: no devices");
        std::vector<VkPhysicalDevice> devices(count);
        if(vkEnumeratePhysicalDevices(instance,&count,devices.data())!=VK_SUCCESS)qFatal("dma: device query failed");
        for(auto dev:devices) {
            auto gpu=portalDevice(dev);
            if(!gpu)continue;
            render=gpu->render;
            auto addFormatGroup=[&](VkFormat vkFmt,std::initializer_list<uint32_t> fourccs){
                VkDrmFormatModifierPropertiesListEXT mods{};
                mods.sType=VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
                VkFormatProperties2 fmt{};
                fmt.sType=VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
                fmt.pNext=&mods;
                vkGetPhysicalDeviceFormatProperties2(dev,vkFmt,&fmt);
                if(!mods.drmFormatModifierCount || mods.drmFormatModifierCount>256)return;
                std::vector<VkDrmFormatModifierPropertiesEXT> data(mods.drmFormatModifierCount);
                mods.pDrmFormatModifierProperties=data.data();
                vkGetPhysicalDeviceFormatProperties2(dev,vkFmt,&fmt);
                for(const auto& f:data){
                    if(f.drmFormatModifierPlaneCount!=1 || f.drmFormatModifier==DRM_FORMAT_MOD_INVALID ||
                        !(f.drmFormatModifierTilingFeatures&VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))continue;
                    for(const auto rgb:fourccs){
                        if(!supported(rgb,f.drmFormatModifier)){
                            indices.push_back(formats.size());
                            formats.push_back({rgb,0,f.drmFormatModifier});
                        }
                    }
                }
            };
            // Advertise both BGRA (Chromium/Qt) and RGBA (Gecko/Firefox/Zen WebRender)
            // formats supported by broker.cpp.
            addFormatGroup(VK_FORMAT_B8G8R8A8_UNORM,{DRM_FORMAT_ARGB8888,DRM_FORMAT_XRGB8888});
            addFormatGroup(VK_FORMAT_R8G8B8A8_UNORM,{DRM_FORMAT_ABGR8888,DRM_FORMAT_XBGR8888});
            if(formats.empty())qFatal("dma: no modifiers");
            fprintf(stderr,"dma: %s render=%u:%u tuples=%zu\n",gpu->properties.deviceName,major(render),minor(render),formats.size());
            break;
        }
        vkDestroyInstance(instance,nullptr);
        if(formats.empty())qFatal("dma: incompatible DRM node or format");
        table=memfd_create("apf-formats",MFD_CLOEXEC|MFD_ALLOW_SEALING);
        const auto bytes=formats.size()*sizeof(Format);
        if(table<0 || write(table,formats.data(),bytes)!=ssize_t(bytes) ||
           fcntl(table,F_ADD_SEALS,F_SEAL_SHRINK|F_SEAL_GROW|F_SEAL_WRITE|F_SEAL_SEAL)!=0)
            qFatal("dma: cannot initialize format table");
    }
public:
    const uint32_t session=QRandomGenerator::system()->generate()|1u;
    void retire(uint32_t id) {
        if(socket<0)return;
        Frame f{};memcpy(f.tag,"DEL2",4);f.session=session;f.id=id;
        // Eviction is bounded even when the broker socket is temporarily full.
        (void)::send(socket,&f,sizeof f,MSG_DONTWAIT|MSG_NOSIGNAL);
    }
    void initialize(QWaylandCompositor& comp) {
        if(qEnvironmentVariableIsSet("TUXINTOSH_SHM_ONLY"))return;
        const auto path=qgetenv("TUXINTOSH_GPU_SOCKET");
        if(path.isEmpty())return;
        sockaddr_un sa{};sa.sun_family=AF_UNIX;
        if(!path.startsWith('/') || path.size()>=qsizetype(sizeof sa.sun_path))qFatal("dma: bad socket path");
        memcpy(sa.sun_path,path.constData(),path.size()+1);
        socket=::socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
        if(socket<0 || ::connect(socket,reinterpret_cast<sockaddr*>(&sa),sizeof sa))qFatal("dma: cannot connect to receiver");
        ucred cred{};socklen_t n=sizeof cred;
        if(getsockopt(socket,SOL_SOCKET,SO_PEERCRED,&cred,&n) || cred.uid!=getuid())qFatal("dma: wrong receiver uid");
        query();
        manager=QWaylandCompositorPrivate::get(&comp)->bufferManager();
        global=wl_global_create(comp.display(),&zwp_linux_dmabuf_v1_interface,4,this,bind);
        if(!manager || !global)qFatal("dma: registration failed");
    }
    int readySocket()const{return socket;}
    template<class F> void poll(F complete) {
        if(socket<0)return;
        for(int budget=0;budget<64;budget++){
            Ack r{};
            auto n=recv(socket,&r,sizeof r,MSG_DONTWAIT|MSG_TRUNC);
            if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK))break;
            if(n<0 && errno==EINTR)continue;
            auto it=pending.find({r.id,r.seq});
            bool ready=!memcmp(r.tag,"RDY2",4);
            if(n!=sizeof r || (!ready && memcmp(r.tag,"REL1",4)) || it==pending.end()){
                fprintf(stderr,"dma: receiver disconnected or invalid release\n");
                stopping=2;return;
            }
            complete(r.id,r.seq,it->second);
            if(!ready)pending.erase(it);
        }
    }
    static Buffer* get(wl_resource* r){
        if(!r || !wl_resource_instance_of(r,&wl_buffer_interface,&buf_iface))return nullptr;
        return static_cast<Buffer*>(wl_resource_get_user_data(r));
    }
    bool send(Buffer& b,const QWaylandBufferRef& ref,uint32_t id,uint32_t seq,QWaylandSurface* surface){
        if(pending.size()>=24)return false;
        Frame frame=b.frame;frame.id=id;frame.seq=seq;frame.session=session;
        alignas(cmsghdr) char aux[CMSG_SPACE(sizeof(int))]{};
        iovec io{&frame,sizeof frame};msghdr msg{};msg.msg_iov=&io;msg.msg_iovlen=1;
        msg.msg_control=aux;msg.msg_controllen=sizeof aux;
        auto* c=CMSG_FIRSTHDR(&msg);c->cmsg_len=CMSG_LEN(sizeof(int));c->cmsg_level=SOL_SOCKET;c->cmsg_type=SCM_RIGHTS;
        memcpy(CMSG_DATA(c),&b.fd,sizeof b.fd);
        if(sendmsg(socket,&msg,MSG_DONTWAIT|MSG_NOSIGNAL)!=sizeof frame){
            if(errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR)stopping=2;
            return false;
        }
        pending.emplace(std::make_pair(id,seq),Pending{ref,b.size(),surface->destinationSize(),surface->sourceGeometry(),
            frame.format==DRM_FORMAT_XRGB8888 || surface->isOpaque()});
        return true;
    }
    ~Dma(){
        pending.clear();
        if(global)wl_global_destroy(global);
        if(socket>=0)close(socket);
        if(table>=0)close(table);
    }
};
}
