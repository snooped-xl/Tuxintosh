// SPDX-License-Identifier: GPL-3.0-or-later
#include "wire.hpp"
#include <list>
#include <iterator>
#include <chrono>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
static volatile sig_atomic_t stopping=0;
static void stop(int){stopping=1;}
static constexpr auto SRC=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,DST=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,GENERAL=VK_IMAGE_LAYOUT_GENERAL;
static constexpr auto RD=VK_ACCESS_TRANSFER_READ_BIT,WR=VK_ACCESS_TRANSFER_WRITE_BIT;
static constexpr auto WANT=VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
static constexpr auto IMPORT=VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
static void waitWriter(int fd){
    dma_buf_export_sync_file sync{DMA_BUF_SYNC_READ,-1};FD fence;
    if(ioctl(fd,DMA_BUF_IOCTL_EXPORT_SYNC_FILE,&sync)==0)fence=FD(sync.fd);
    else check(errno==ENOTTY || errno==EINVAL || errno==ENOSYS,"DMA_BUF_IOCTL_EXPORT_SYNC_FILE");
    pollfd p{fence.fd<0?fd:fence.fd,POLLIN,0};
    int n=poll(&p,1,3000);check(n==1 && (p.revents&POLLIN) && !(p.revents&(POLLERR|POLLNVAL)),"DMA writer did not complete");
}
struct Broker:GPU{
    string base; bool debug;uint64_t count=0;
    using Clock=std::chrono::steady_clock;
    static constexpr auto idleGrace=std::chrono::milliseconds(250);
    static constexpr auto supersededGrace=std::chrono::milliseconds(90);
    static constexpr auto activeGrace=std::chrono::milliseconds(120);
    static constexpr auto fastPeriod=std::chrono::milliseconds(24);
    // Track only the most recent publisher. Interleaved windows or a change
    // of image layout simply retain the longer idle deadline.
    struct Cadence {
        int peer=-1;
        Frame last{};
        Clock::time_point stamp{};
        unsigned intervals=0;
        bool active(const Frame& f,int producer,Clock::time_point now){
            bool continuous=peer==producer && f.session==last.session && f.id==last.id &&
                f.seq>last.seq && f.w==last.w && f.h==last.h && f.format==last.format &&
                f.mod==last.mod && f.stride==last.stride && now>stamp && now-stamp<=fastPeriod;
            intervals=continuous?std::min(2u,intervals+1):0;
            last=f;peer=producer;stamp=now;
            return intervals==2;
        }
    } cadence;
    static constexpr auto retryDelay=std::chrono::milliseconds(10);
    // The compositor keeps its Wayland buffer alive during a lease. A ready
    // (RDY2) packet does not release the client buffer. A subsequent REL1
    // follows the copy or downstream Vulkan fence. Unclaimed frames may
    // also retire when the one consumer has already skipped past them.
    struct Lease {
        Frame frame;
        FD source;
        int producer,consumer;
        Clock::time_point expiry;
        Clock::time_point retire=expiry;
        bool releasePending=false;
        bool olderUnclaimed(int peer,const Frame& newer) const {
            return !releasePending && consumer<0 && producer==peer &&
                   frame.session==newer.session && frame.id==newer.id && frame.seq<newer.seq;
        }
    };
    std::list<Lease> leases;
    bool direct=false;
    struct Snapshot {Resource buffer;Response info;};
    // The current and two preceding frames absorb presentation jitter. Bound
    // allocation even when a client never destroys transients or never draws.
    std::list<Snapshot> ready;
    uint64_t pinned=0;
    static constexpr uint64_t limit=256ull<<20;
    void prune(uint32_t session,uint32_t id,unsigned keep){
        for(auto it=ready.begin();it!=ready.end();){
            if(it->info.session!=session || it->info.id!=id){++it;continue;}
            if(keep){--keep;++it;continue;}
            pinned-=it->buffer->req.size;
            it=ready.erase(it);
        }
    }
    explicit Broker(string path,bool capture):base(std::move(path)),debug(capture){
        const char* raw=getenv("TUXINTOSH_PORTAL_DIRECT");
        direct=(!debug && raw && !strcmp(raw,"1"));
        if(debug) {
            struct stat st{};check(lstat((base+".capture").c_str(),&st)<0 && errno==ENOENT,"remove stale debug trigger before launch");
        }
    }
    bool trigger(){
        if(!debug)return false;
        string path=base+".capture";struct stat s{};
        if(lstat(path.c_str(),&s)!=0)return false;
        if(!S_ISREG(s.st_mode) || s.st_uid!=getuid() || s.st_nlink!=1 || s.st_size!=0)return false;
        return unlink(path.c_str())==0;
    }
    void save(const Resource &readback,size_t size,const Frame &f){
        string file=base+".bgra",tmp=file+".tmp";
        FD out(open(tmp.c_str(),O_WRONLY|O_CLOEXEC|O_NOFOLLOW|O_EXCL|O_CREAT,0600));sys(out.fd>=0,"debug output");
        void *data=nullptr;VK(vkMapMemory(dev,readback->mem,0,size,0,&data));
        size_t offset=0;
        while(offset<size){
            ssize_t n=write(out.fd,static_cast<char*>(data)+offset,size-offset);
            if(n<0 && errno==EINTR)continue;
            if(n<=0)break;
            offset+=n;
        }
        vkUnmapMemory(dev,readback->mem);
        if(offset!=size || rename(tmp.c_str(),file.c_str())){unlink(tmp.c_str());throw runtime_error("debug write failed");}
        fprintf(stderr,"capture seq=%u width=%u height=%u bytes=%zu\n",f.seq,f.w,f.h,size);
    }
    Resource import(const Frame &f,VkFormat fmt,FD &fd) {
        const bool implicit=f.mod==DRM_FORMAT_MOD_INVALID;
        auto mod=implicit?uint64_t(0):f.mod;
        auto tiling=DRM;
        if(!(features(fmt,mod,WANT)&IMPORT)){
            check(!mod && (features(fmt,0,WANT,VK_IMAGE_TILING_LINEAR)&IMPORT),"unsupported DMA-BUF modifier");
            tiling=VK_IMAGE_TILING_LINEAR;
        }
        VkSubresourceLayout layout{};layout.offset=f.offset;layout.rowPitch=f.stride;
        VkImageDrmFormatModifierExplicitCreateInfoEXT drm{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
        drm.drmFormatModifier=mod;drm.drmFormatModifierPlaneCount=1;drm.pPlaneLayouts=&layout;
        VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,tiling==DRM?&drm:nullptr};ext.handleTypes=DMA;
        auto r=image(f.w,f.h,fmt,WANT,tiling,&ext);
        if(tiling!=DRM){
            VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT,0,0};VkSubresourceLayout actual{};
            vkGetImageSubresourceLayout(dev,r->img,&sub,&actual);
            check(actual.offset==f.offset && actual.rowPitch==f.stride,"linear DMA pitch mismatch");
        }
        VkMemoryFdPropertiesKHR properties{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};VK(fdprops(dev,DMA,fd.fd,&properties));
        auto length=lseek(fd.fd,0,SEEK_END);
        if(length>=0){
            lseek(fd.fd,0,SEEK_SET);
            check(uint64_t(length)>=r->req.size && (mod || uint64_t(length)>=uint64_t(f.offset)+uint64_t(f.h-1)*f.stride+4*f.w),"short DMA-BUF");
        }
        allocate(r,properties.memoryTypeBits,0,DMA,&fd);
        return r;
    }
    void validate(const Frame& f){
        check(!memcmp(f.tag,"DMA2",4) && f.session && f.id && f.seq && !f.reserved && f.planes==1 && f.w>0 && f.h>0 && f.w<=8192 && f.h<=8192 && uint64_t(f.w)*f.h<=16777216 &&
            f.stride>=4*f.w && f.stride<=262144 && !(f.flags&~1u),"invalid DMA2 descriptor");
        const bool rgba=f.format==DRM_FORMAT_XBGR8888 || f.format==DRM_FORMAT_ABGR8888;
        check(rgba || f.format==DRM_FORMAT_XRGB8888 || f.format==DRM_FORMAT_ARGB8888,"unsupported DRM fourcc");
    }
    void push(const Frame& f,FD fd){
        const bool rgba=f.format==DRM_FORMAT_XBGR8888 || f.format==DRM_FORMAT_ABGR8888;
        bool opaque=f.format==DRM_FORMAT_XRGB8888 || f.format==DRM_FORMAT_XBGR8888;
        if(count<3)fprintf(stderr,"DMA2 id=%u seq=%u %ux%u fourcc=0x%x stride=%u offset=%u modifier=0x%016lx flags=%u\n",f.id,f.seq,f.w,f.h,f.format,f.stride,f.offset,f.mod,f.flags);
        auto source=import(f,rgba?RGBA:BGRA,fd);
        size_t bytes=size_t(f.w)*f.h*4;
        auto out=buffer(bytes);Resource convert,readback;
        if(rgba || f.flags){
            convert=image(f.w,f.h,BGRA,WANT|VK_IMAGE_USAGE_TRANSFER_DST_BIT,VK_IMAGE_TILING_OPTIMAL,nullptr);
            allocate(convert,~0u,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        }
        if(trigger())readback=buffer(bytes,true);
        begin();
        imagebar(source->img,GENERAL,SRC,0,RD,FOREIGN,family);
        if(convert){
            imagebar(convert->img,VK_IMAGE_LAYOUT_UNDEFINED,DST,0,WR);
            VkImageBlit b{};b.srcSubresource=b.dstSubresource=BASE;
            b.srcOffsets[1]=b.dstOffsets[1]={int32_t(f.w),int32_t(f.h),1};
            if(f.flags&1)std::swap(b.srcOffsets[0].y,b.srcOffsets[1].y);
            vkCmdBlitImage(cmd,source->img,SRC,convert->img,DST,1,&b,VK_FILTER_NEAREST);
            imagebar(convert->img,DST,SRC,WR,RD);
        }
        VkBufferImageCopy region{};region.imageSubresource=BASE;region.imageExtent={f.w,f.h,1};
        vkCmdCopyImageToBuffer(cmd,convert?convert->img:source->img,SRC,out->buf,1,&region);
        imagebar(source->img,SRC,GENERAL,RD,0,family,FOREIGN);
        if(readback){
            bufbar(out->buf,WR,RD);
            VkBufferCopy copy{0,0,bytes};vkCmdCopyBuffer(cmd,out->buf,readback->buf,1,&copy);
        }
        bufbar(out->buf,readback?WR|RD:WR,0,family,EXTERNAL);
        finish();
        if(readback)try{save(readback,bytes,f);}catch(const std::exception &e){fprintf(stderr,"debug: %s\n",e.what());}
        auto sz=out->req.size;
        Response info{{'G','P','U','2'},f.session,f.id,f.seq,f.w,f.h,uint32_t(sz),uint32_t(sz>>32),out->type,uint32_t(opaque)};
        prune(f.session,f.id,6);
        ready.push_front({std::move(out),info});
        pinned+=sz;
        while(pinned>limit || ready.size()>72){
            pinned-=ready.back().buffer->req.size;
            ready.pop_back();
        }
        if(++count<=3 || count%300==0)fprintf(stderr,"GPU2 seq=%u alloc=%lu type=%u flags=%u frames=%lu\n",f.seq,sz,info.type,info.flags,count);
    }
    bool release(const Lease& lease){
        Ack a{{'R','E','L','1'},lease.frame.id,lease.frame.seq};
        ssize_t n;
        do { n=send(lease.producer,&a,sizeof a,MSG_NOSIGNAL|MSG_DONTWAIT); }
        while(n<0 && errno==EINTR);
        return n==sizeof a;
    }
    // A snapshot, DON2 or consumer disconnect has finished using the source.
    // If the producer's socket is full, keep one bounded lease slot for its
    // acknowledgement. Never snapshot it again or hand it to another reader.
    auto finishLease(std::list<Lease>::iterator it,Clock::time_point now=Clock::now()){
        if(release(*it))return leases.erase(it);
        it->consumer=-1;
        it->releasePending=true;
        it->retire=now+retryDelay;
        return std::next(it);
    }
    void publish(const Frame& f,FD fd,int producer,Clock::time_point now=Clock::now()){
        // Newer publication alone does not prove a skip. Shorten only the
        // snapshot deadline for earlier unclaimed frames of this same view.
        // Measure from original publication so a burst cannot defer retirement.
        for(auto& prev:leases){
            if(prev.olderUnclaimed(producer,f))
                prev.retire=prev.expiry-idleGrace+supersededGrace;
        }
        leases.push_back({f,std::move(fd),producer,-1,now+idleGrace});
        // A busy swapchain may have no fourth image to publish when its
        // consumer stalls. Preserve the newest unclaimed frame on the GPU
        // and return its source sooner. expire() never touches a held frame.
        if(cadence.active(f,producer,now))leases.back().retire=now+activeGrace;
    }
    void retireSkipped(std::list<Lease>::iterator claimed){
        // SurfaceHost keeps at most one upload pending per view. A RAW2
        // handoff proves that earlier unclaimed frames have been skipped.
        // Arrival alone is insufficient. Preserve every GPU-held lease,
        // the current RAW2 -> GET2 fallback and the latest idle snapshot.
        const auto& f=claimed->frame;
        for(auto it=leases.begin();it!=claimed;){
            if(it->olderUnclaimed(claimed->producer,f) && release(*it)){
                it=leases.erase(it);
            }else ++it; // Backpressure keeps the lease on its normal expiry path.
        }
    }
    void disconnect(int peer){
        if(cadence.peer==peer)cadence={};
        for(auto it=leases.begin();it!=leases.end();){
            if(it->producer==peer){it=leases.erase(it);continue;}
            if(it->consumer==peer){it=finishLease(it);continue;}
            ++it;
        }
    }
    int next_ms(Clock::time_point now=Clock::now()) const {
        if(leases.empty())return 500;
        auto delay=idleGrace;
        for(const auto& item:leases){
            if(item.consumer>=0)continue;
            if(item.retire<=now)return 0;
            delay=std::min(delay,std::chrono::ceil<std::chrono::milliseconds>(item.retire-now));
        }
        return int(delay.count());
    }
    void expire(Clock::time_point now=Clock::now()){
        for(auto it=leases.begin();it!=leases.end();){
            if(it->consumer>=0 || it->retire>now){++it;continue;}
            // A late RAW2 or GET2 must still find the exact snapshot. Claimed
            // images stay leased until the downstream fence completes.
            if(!it->releasePending){
                if(it->retire==it->expiry-idleGrace+activeGrace && now<it->expiry){
                    // This early copy is optional. Keep the original descriptor
                    // eligible for direct import if resources are scarce.
                    FD copy(fcntl(it->source.fd,F_DUPFD_CLOEXEC,0));
                    it->retire=it->expiry;
                    if(copy.fd<0){++it;continue;}
                    try{push(it->frame,std::move(copy));}
                    catch(const std::exception&){++it;continue;}
                    it=finishLease(it,now);
                    continue;
                }
                try{push(it->frame,std::move(it->source));}
                catch(const std::exception& e){fprintf(stderr,"lease snapshot: %s\n",e.what());}
            }
            it=finishLease(it,now);
        }
    }
    bool serve(int sock,bool consumer){
        if(consumer){
            Request r{};if(!receive(sock,&r,sizeof r,nullptr))return false;
            const bool raw=!memcmp(r.tag,"RAW2",4),done=!memcmp(r.tag,"DON2",4);
            check(raw || done || !memcmp(r.tag,"GET2",4),"invalid GET2");
            for(auto it=leases.begin();it!=leases.end();++it){
                auto& f=it->frame;
                if(it->releasePending || f.session!=r.session || f.id!=r.id || f.seq!=r.seq)continue;
                if(done){
                    if(it->consumer!=sock)return false;
                    finishLease(it);return false;
                }
                if(it->consumer>=0 && it->consumer!=sock)return false;
                if(raw){
                    if(it->consumer>=0)return false;
                    const bool opaque=f.format==DRM_FORMAT_XRGB8888 || f.format==DRM_FORMAT_XBGR8888;
                    Response info{{'R','A','W','2'},f.session,f.id,f.seq,f.w,f.h,f.offset,f.stride,
                        f.format,uint32_t(opaque) | ((f.flags & 1u) << 1),f.mod};
                    sendfd(sock,&info,sizeof info,it->source.fd);
                    it->consumer=sock;
                    retireSkipped(it);
                    return true;
                }
                // Either the device lacks direct import or importing this
                // layout failed. Materialize a snapshot from the same frame.
                push(f,std::move(it->source));
                finishLease(it);break;
            }
            if(done)return false;
            for(auto it=ready.begin();it!=ready.end();++it){
                const auto& info=it->info;
                if(info.session!=r.session || info.id!=r.id || info.seq!=r.seq)continue;
                FD fd=exportfd(it->buffer,OPAQUE);
                sendfd(sock,&info,sizeof info,fd.fd);
                // An exclusive allocation is acquired once by the downstream queue.
                pinned-=it->buffer->req.size;ready.erase(it);return true;
            }
            return false;
        } else {
            FD fd;Frame f{};if(!receive(sock,&f,sizeof f,&fd,true))return false;
            if(fd.fd<0){
                check(!memcmp(f.tag,"DEL2",4) && f.session && f.id && !f.seq,"bad retire");
                if(cadence.peer==sock && cadence.last.session==f.session && cadence.last.id==f.id)
                    cadence={};
                prune(f.session,f.id,0);
                for(auto it=leases.begin();it!=leases.end();){
                    if(!it->releasePending && it->consumer<0 && it->producer==sock &&
                       it->frame.session==f.session && it->frame.id==f.id){
                        it=finishLease(it);
                    }else ++it;
                }
                return true;
            }
            validate(f);waitWriter(fd.fd);
            if(direct && leases.size()<32 && f.mod!=DRM_FORMAT_MOD_INVALID &&
               (f.format==DRM_FORMAT_XRGB8888 || f.format==DRM_FORMAT_ARGB8888 ||
                f.format==DRM_FORMAT_XBGR8888 || f.format==DRM_FORMAT_ABGR8888)){
                Ack a{{'R','D','Y','2'},f.id,f.seq};sendfd(sock,&a,sizeof a);
                publish(f,std::move(fd),sock);
                return true;
            }
            push(f,std::move(fd));
            Ack a{{'R','E','L','1'},f.id,f.seq};sendfd(sock,&a,sizeof a);
        }
        return true;
    }
};
struct Listener{
    FD fd;string name;
    explicit Listener(string path):fd(socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0)),name(std::move(path)){
        auto a=addr(name);sys(fd.fd>=0,"socket");sys(bind(fd.fd,(sockaddr*)&a,sizeof(a))==0,"bind");sys(listen(fd.fd,16)==0,"listen");
    }
    ~Listener(){unlink(name.c_str());}
};
struct Peer{FD fd;bool consumer;};
int main(int argc,char **argv){
    try{
        umask(0077);signal(SIGPIPE,SIG_IGN);signal(SIGTERM,stop);signal(SIGINT,stop);
        if(argc==2 && !strcmp(argv[1],"--formats")){GPU gpu;gpu.formats();return 0;}
        check(argc==1 || (argc==2 && !strcmp(argv[1],"--capture")),"usage: broker [--capture|--formats]");
        const char *var=getenv("TUXINTOSH_GPU_SOCKET");check(var && *var,"missing TUXINTOSH_GPU_SOCKET");
        string path=var;Broker gpu(path,argc==2);Listener in(path),out(path+".out");
        std::vector<Peer> peers;fprintf(stderr,"broker ready capture=%d\n",argc==2);
        while(!stopping){
            std::vector<pollfd> ps={{in.fd.fd,POLLIN,0},{out.fd.fd,POLLIN,0}};
            for(auto& p:peers)ps.push_back({p.fd.fd,POLLIN,0});
            int ready=poll(ps.data(),ps.size(),gpu.next_ms());if(ready<0 && errno==EINTR)continue;sys(ready>=0,"poll");
            for(int i=int(peers.size())-1;i>=0;i--){
                if(!ps[i+2].revents)continue;
                auto &p=peers[i];
                try{if((ps[i+2].revents&POLLIN) && gpu.serve(p.fd.fd,p.consumer))continue;}
                catch(const std::exception &e){fprintf(stderr,"reject %s: %s\n",p.consumer?"consumer":"producer",e.what());}
                gpu.disconnect(p.fd.fd);
                peers.erase(peers.begin()+i);
            }
            gpu.expire();
            for(int k=0;k<2;k++)if(ps[k].revents&POLLIN){
                FD fd(accept4(ps[k].fd,nullptr,nullptr,SOCK_NONBLOCK|SOCK_CLOEXEC));
                ucred cred{};socklen_t size=sizeof cred;
                if(fd.fd>=0 && peers.size()<32 && getsockopt(fd.fd,SOL_SOCKET,SO_PEERCRED,&cred,&size)==0 && cred.uid==getuid())
                    peers.push_back({std::move(fd),k==1});
            }
        }
        return 0;
    }catch(const std::exception &e){fprintf(stderr,"broker: %s\n",e.what());return 1;}
}
