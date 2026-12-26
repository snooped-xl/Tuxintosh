// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QtWaylandCompositor/private/qwlregion_p.h>
#include <QElapsedTimer>
#include <QSocketNotifier>
#include <cmath>
#include <functional>
#include "relative-pointer.h"
#include "pointer-constraints.h"

// Per compositor only. Relative input is opt-in at BOTH ends: the Wayland
// client requests a lock and the outer window confirms the current F6 grab.
// No global mouse listener, warping or reconstruction of deltas from AppKit.
class PointerBridge final : public QObject {
    struct Constraint {
        PointerBridge* owner;
        wl_resource* resource;
        QPointer<QWaylandSurface> surface;
        bool lock,persistent,used=false;
        QRegion region,pending;
        bool pendingRegion=false;
        QMetaObject::Connection commit;
        Constraint(PointerBridge* p,wl_resource* r,QWaylandSurface* s,bool l,bool persist)
            :owner(p),resource(r),surface(s),lock(l),persistent(persist){}
    };
    std::set<Constraint*> constraints;
    std::set<wl_resource*> relative;
    wl_global *relativeGlobal=nullptr,*constraintGlobal=nullptr;
    int sock=-1;
    sockaddr_un dest{};
    QByteArray local;
    QElapsedTimer clock;
    qint64 lastRequest=-1000,lastAck=-1000;
    uint32_t current=0;
    QPointer<QWaylandSurface> focused;
    QPointF cursor;
    Constraint *wanted=nullptr,*active=nullptr;
    QSocketNotifier *watch=nullptr;
    using Moves=std::function<void(uint32_t,QPointF)>;
    Moves move;
    static void destroy(wl_client*,wl_resource* r){wl_resource_destroy(r);}
    static PointerBridge* owner(wl_resource* r){
        return static_cast<PointerBridge*>(wl_resource_get_user_data(r));
    }
    static void makeRelative(wl_client* c,wl_resource* mgr,uint32_t id,wl_resource*){
        static const struct zwp_relative_pointer_v1_interface iface{destroy};
        auto* r=wl_resource_create(c,&zwp_relative_pointer_v1_interface,1,id);
        if(!r){wl_client_post_no_memory(c);return;}
        auto* self=owner(mgr);
        self->relative.insert(r);
        wl_resource_set_implementation(r,&iface,self,[](wl_resource* resource){
            owner(resource)->relative.erase(resource);
        });
    }
    static void bindRelative(wl_client* c,void* ptr,uint32_t,uint32_t id){
        static const struct zwp_relative_pointer_manager_v1_interface iface{destroy,makeRelative};
        auto* r=wl_resource_create(c,&zwp_relative_pointer_manager_v1_interface,1,id);
        if(!r){wl_client_post_no_memory(c);return;}
        wl_resource_set_implementation(r,&iface,ptr,nullptr);
    }
    static QRegion rects(wl_resource* region){
        if(region)return QtWayland::Region::fromResource(region)->region();
        return QRegion(0,0,16384,16384);
    }
    static void updateRegion(wl_client*,wl_resource* r,wl_resource* region){
        auto* p=static_cast<Constraint*>(wl_resource_get_user_data(r));
        p->pending=rects(region);p->pendingRegion=true;
    }
    // A hint is advisory. The host restores its own cursor at release.
    static void cursorHint(wl_client*,wl_resource*,wl_fixed_t,wl_fixed_t){}
    template<bool lock>
    static void makeConstraint(wl_client* c,wl_resource* mgr,uint32_t id,
                              wl_resource* surface,wl_resource*,wl_resource* region,uint32_t lifetime){
        static const struct zwp_locked_pointer_v1_interface lockImpl{destroy,cursorHint,updateRegion};
        static const struct zwp_confined_pointer_v1_interface confineImpl{destroy,updateRegion};
        auto* self=owner(mgr);
        auto* s=QWaylandSurface::fromResource(surface);
        if(!s)return;
        for(auto* p:self->constraints)if(p->surface==s && !p->used){
            wl_resource_post_error(mgr,ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,"pointer already constrained");
            return;
        }
        auto* r=wl_resource_create(c,lock?&zwp_locked_pointer_v1_interface:&zwp_confined_pointer_v1_interface,1,id);
        if(!r){wl_client_post_no_memory(c);return;}
        auto* p=new Constraint(self,r,s,lock,lifetime==ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
        p->region=rects(region);
        p->commit=connect(s,&QWaylandSurface::redraw,self,[p]{
            if(p->pendingRegion){p->region=p->pending;p->pendingRegion=false;}
        });
        self->constraints.insert(p);
        wl_resource_set_implementation(r,lock?static_cast<const void*>(&lockImpl):static_cast<const void*>(&confineImpl),p,[](wl_resource* r){
            auto* p=static_cast<Constraint*>(wl_resource_get_user_data(r));
            auto* self=p->owner;
            if(self->wanted==p)self->drop(false);
            self->constraints.erase(p);
            disconnect(p->commit);delete p;
        });
    }
    static void bindConstraints(wl_client* c,void* ptr,uint32_t,uint32_t id){
        static const struct zwp_pointer_constraints_v1_interface iface{destroy,makeConstraint<true>,makeConstraint<false>};
        auto* r=wl_resource_create(c,&zwp_pointer_constraints_v1_interface,1,id);
        if(!r){wl_client_post_no_memory(c);return;}
        wl_resource_set_implementation(r,&iface,ptr,nullptr);
    }
    void tell(const char* op){
        if(sock<0 || !current)return;
        char line[80];
        int n=snprintf(line,sizeof(line),"%s %d %u",op,getpid(),current);
        (void)sendto(sock,line,n,MSG_NOSIGNAL|MSG_DONTWAIT,reinterpret_cast<sockaddr*>(&dest),sizeof dest);
    }
    void drop(bool notify=true){
        if(wanted)tell("UNLOCK");
        if(active && notify){
            if(active->lock)zwp_locked_pointer_v1_send_unlocked(active->resource);
            else zwp_confined_pointer_v1_send_unconfined(active->resource);
            if(!active->persistent)active->used=true;
        }
        lastRequest=-1000;wanted=active=nullptr;
    }
    bool allowed(Constraint* p,const QPointF& pos)const {
        if(!p || p->used || !focused || p->surface!=focused || !focused->hasContent())return false;
        const QPoint point(int(std::floor(pos.x())),int(std::floor(pos.y())));
        return QRect(QPoint(),focused->destinationSize()).contains(point) &&
            p->region.contains(point) && focused->inputRegionContains(point);
    }
    void readHost(){
        for(int i=0;i<512;i++){
            char line[128]{};
            sockaddr_un src{};socklen_t size=sizeof src;
            auto n=recvfrom(sock,line,sizeof(line)-1,MSG_DONTWAIT|MSG_TRUNC,reinterpret_cast<sockaddr*>(&src),&size);
            if(n<0)break;
            if(n<=0 || size_t(n)>=sizeof line || src.sun_family!=AF_UNIX ||
               strncmp(src.sun_path,dest.sun_path,sizeof dest.sun_path)!=0)continue;
            unsigned id;double x,y;
            if(sscanf(line,"ACTIVE %u",&id)==1 && id==current && allowed(wanted,cursor)){
                lastAck=clock.elapsed();
                if(!active){
                    active=wanted;
                    if(active->lock)zwp_locked_pointer_v1_send_locked(active->resource);
                    else zwp_confined_pointer_v1_send_confined(active->resource);
                }
            }else if(sscanf(line,"CANCEL %u",&id)==1 && id==current){
                drop();lastRequest=clock.elapsed();
            }else if(sscanf(line,"REL %u %lf %lf",&id,&x,&y)==3 && id==current &&
                     std::isfinite(x) && std::isfinite(y) && std::abs(x)<=32768 && std::abs(y)<=32768 &&
                     allowed(active,cursor) && clock.elapsed()-lastAck<=750){
                auto now=uint64_t(clock.nsecsElapsed()/1000);
                auto dx=wl_fixed_from_double(x),dy=wl_fixed_from_double(y);
                for(auto* r:relative)if(wl_resource_get_client(r)==wl_resource_get_client(active->resource))
                    zwp_relative_pointer_v1_send_relative_motion(r,now>>32,uint32_t(now),dx,dy,dx,dy);
                if(!active->lock){
                    // Keep the virtual pointer in the surface and client region.
                    auto size=focused->destinationSize();
                    QPointF to(std::clamp(cursor.x()+x,0.,double(size.width()-1)),
                               std::clamp(cursor.y()+y,0.,double(size.height()-1)));
                    if(allowed(active,to)){cursor=to;move(current,cursor);}
                }
            }
        }
        if(focused)wl_display_flush_clients(focused->compositor()->display());
    }
public:
    void setup(wl_display* display,Moves callback){
        const auto dir=qgetenv("TUX_SESSION_DIR");
        if(dir.isEmpty())return;
        struct stat st{};
        if(!dir.startsWith('/') || lstat(dir.constData(),&st) || !S_ISDIR(st.st_mode) ||
           st.st_uid!=getuid() || (st.st_mode&077))return;
        const auto host=dir+"/capture.sock";
        local=dir+"/pointer-"+QByteArray::number(getpid())+".sock";
        sockaddr_un sa{};sa.sun_family=dest.sun_family=AF_UNIX;
        if(local.size()>=qsizetype(sizeof sa.sun_path) || host.size()>=qsizetype(sizeof dest.sun_path))return;
        memcpy(sa.sun_path,local.constData(),local.size()+1);
        memcpy(dest.sun_path,host.constData(),host.size()+1);
        sock=socket(AF_UNIX,SOCK_CLOEXEC|SOCK_NONBLOCK|SOCK_DGRAM,0);
        if(sock<0)return;
        if(bind(sock,reinterpret_cast<sockaddr*>(&sa),sizeof sa)){
            close(sock);sock=-1;return;
        }
        relativeGlobal=wl_global_create(display,&zwp_relative_pointer_manager_v1_interface,1,this,bindRelative);
        constraintGlobal=wl_global_create(display,&zwp_pointer_constraints_v1_interface,1,this,bindConstraints);
        clock.start();move=std::move(callback);
        watch=new QSocketNotifier(sock,QSocketNotifier::Read,this);
        connect(watch,&QSocketNotifier::activated,this,[this]{readHost();});
    }
    void focus(uint32_t id,QWaylandSurface* surface,QPointF pos){
        if(sock<0)return;
        if(current!=id || focused!=surface){drop();current=id;focused=surface;}
        if(!active)cursor=pos;
    }
    bool captured()const{return active!=nullptr;}
    void tick(){
        if(sock<0)return;
        auto t=clock.elapsed();
        if(wanted && (!allowed(wanted,cursor) || (active && t-lastAck>750)))drop();
        if(!focused || t-lastRequest<250)return;
        if(!wanted)for(auto* c:constraints)if(allowed(c,cursor)){wanted=c;break;}
        if(wanted){tell("LOCK");lastRequest=t;}
    }
    ~PointerBridge()override{
        drop();delete watch;
        if(sock>=0){close(sock);unlink(local.constData());}
        if(relativeGlobal)wl_global_destroy(relativeGlobal);
        if(constraintGlobal)wl_global_destroy(constraintGlobal);
    }
};
