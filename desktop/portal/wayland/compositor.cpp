// SPDX-License-Identifier: GPL-3.0-or-later
// Independent Wayland display. Only the buffers committed by its own clients
// are published. No X11, desktop screen capture or existing display connection.
#include <QtGui/QGuiApplication>
#include <QtCore/QBuffer>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtWaylandCompositor/QWaylandCompositor>
#include <QtWaylandCompositor/QWaylandOutput>
#include <QtWaylandCompositor/QWaylandViewporter>
#include <QtWaylandCompositor/QWaylandOutputMode>
#include <QtWaylandCompositor/QWaylandSurface>
#include <QtWaylandCompositor/QWaylandView>
#include <QtWaylandCompositor/QWaylandBufferRef>
#include <QtWaylandCompositor/QWaylandSeat>
#include <QtWaylandCompositor/QWaylandPointer>
#include <QtWaylandCompositor/QWaylandKeyboard>
#include <QtWaylandCompositor/QWaylandXdgShell>
#include <QtWaylandCompositor/QWaylandXdgDecorationManagerV1>
#include <QtWaylandCompositor/QWaylandClient>
#include <QtWaylandCompositor/QWaylandKeymap>
#include <wayland-server.h>
#include <QtWaylandCompositor/private/qwayland-server-wayland.h>
#include <xkbcommon/xkbcommon.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/file.h>
#include <sys/inotify.h>
#include "protection.h"
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <unistd.h>

using Top=QWaylandXdgToplevel;
static volatile sig_atomic_t stopping;
static void stop(int){stopping=1;}
static int directory(const char* path) {
    if(!path || path[0]!='/')return -1;
    int fd=open(path,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    struct stat st{};
    if(fd>=0 && !fstat(fd,&st) && st.st_uid==getuid() && !(st.st_mode&0022))return fd;
    if(fd>=0)close(fd);
    return -1;
}
static bool samePipe(int fd,int dir) {
    struct stat current{},path{};
    return !fstat(fd,&current) && S_ISFIFO(current.st_mode) &&
           current.st_nlink==1 && current.st_uid==getuid() &&
           !fstatat(dir,"events",&path,AT_SYMLINK_NOFOLLOW) &&
           current.st_dev==path.st_dev && current.st_ino==path.st_ino;
}
static int eventPipe(int dir) {
    const int flags=O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW;
    if(mkfifoat(dir,"events",0600)){
        // A previous service can have exited without unlinking the FIFO.
        // Only reopen an owned FIFO with no reader. Never remove a foreign
        // path or consume events destined for an existing service.
        struct stat st{};
        if(errno!=EEXIST || fstatat(dir,"events",&st,AT_SYMLINK_NOFOLLOW) ||
           !S_ISFIFO(st.st_mode) || st.st_nlink!=1 || st.st_uid!=getuid())return -1;
        int test=openat(dir,"events",flags|O_WRONLY);
        if(test>=0){close(test);return -1;}
        if(errno!=ENXIO)return -1;
    }
    int fd=openat(dir,"events",flags|O_RDWR);
    if(fd<0)return -1;
    if(!samePipe(fd,dir) || flock(fd,LOCK_EX|LOCK_NB)){close(fd);return -1;}
    // input/ is 0700 and guest-owned. FIFOs have no owner xattr.
    if(fchmod(fd,0622)){close(fd);return -1;}
    return fd;
}
static bool publish(int dir,const QByteArray& name,const QByteArray& bytes,ino_t* inode=nullptr) {
    const QByteArray tmp="."+name+"-"+QByteArray::number(getpid());
    int fd=openat(dir,tmp.constData(),O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0)return false;
    qsizetype off=0;
    while(off<bytes.size()) {
        ssize_t n=write(fd,bytes.constData()+off,bytes.size()-off);
        if(n<0 && errno==EINTR)continue;
        if(n<=0)break;
        off+=n;
    }
    // The pixels and description are separate renames. Identify the exact
    // open file being published, never a later path lookup.
    struct stat st{};
    const bool readable=fchmod(fd,0644)==0 && (!inode || !fstat(fd,&st));
    int r=close(fd);
    if(readable && !r && off==bytes.size() && !renameat(dir,tmp.constData(),dir,name.constData())){
        if(inode)*inode=st.st_ino;
        return true;
    }
    unlinkat(dir,tmp.constData(),0);
    return false;
}
#include "dma.h"
#include "pointer.h"
#include "data_device.h"
#include "selection.h"
#include "activation.h"
#include "presentation.h"
#include <QtWaylandCompositor/private/qwaylandsurface_p.h>
#include <QtWaylandCompositor/private/qwaylandoutput_p.h>
#include <QtWaylandCompositor/private/qwaylandseat_p.h>
#include <QtWaylandCompositor/private/qwaylandpointer_p.h>
#include <QtWaylandCompositor/private/qwaylandxdgshell_p.h>
struct Window {
    int id=0,container=0,sibling=0,stackRevision=0;
    QPoint position;
    bool above=true;
    QPointer<Top> top;
    QPointer<QWaylandXdgPopup> popup;
    QPointer<QWaylandXdgSurface> xdg;
    QSize configured,normal;
    bool full=false,maximized=false,minimized=false,satellite=false;
    int modeRevision=1, visibilityRevision=0;
    static int nextRevision(int& value){
        return value=(value==INT_MAX ? 1 : value+1);
    }
    int minimize=0,drag=0,adjust=0,edges=0,raised=0;
    QPointer<QWaylandSurface> surface;
    QPointer<QWaylandView> view;
    QSize size,destination;
    QRectF source;
    bool opaque=false;
    QByteArray prefix;
    ino_t shmInode=0;
    QByteArray jsonPrefix, jsonSuffix;
    QSize cachedSize, cachedDest;
    QRectF cachedSource;
    int cachedOwner=-1, cachedScale=0;
    bool cachedOpaque=false, cachedDma=false, cachedPassThrough=false;
    bool metadata=true, published=false, dma=false, retry=false;
    bool redrawQueued=false, sentOnCommit=false, dismissed=false, popupGrab=false;
    qint64 seq=0,sent=0;
    uint64_t commits=0;
};
struct Portal : QObject {
    int bridge=-1,input=-1,next=1,keyboard=0,mouse=0;
    QSize target,screenSize;
    QPointF pointerPosition;
    int fifo=-1;
    QByteArray lines;
    QWaylandCompositor comp;
    apf::Dma gpu;
    PointerBridge pointer;
    DataDeviceBridge dataDevice;
    SelectionBridge selection;
    Activation activation;
    Presentation presentation;
    QWaylandOutput* output=nullptr;
    QWaylandSeat* seat=nullptr;
    // QtWaylandCompositor (including Qt 6.12) still advertises a v4 wl_seat
    // and a v1 wl_data_device_manager. Native Chromium/Electron clients batch
    // wheel input until wl_pointer.frame (v5) and never scroll on v4; modern
    // Offer v5 wl_seat (except to xwayland-satellite, which translates v4->v5).
    // DataDeviceBridge supplies a spec-compliant v1-v3 wl_data_device_manager
    // for clients including GLFW/kitty, Chromium and GTK4.
    wl_global* framedSeat=nullptr;
    static bool isSatellite(const wl_client* client){
        pid_t pid=0;
        wl_client_get_credentials(const_cast<wl_client*>(client),&pid,nullptr,nullptr);
        return QFile::symLinkTarget(QStringLiteral("/proc/%1/exe").arg(pid))
            .endsWith(QStringLiteral("/xwayland-satellite"));
    }
    static bool seatFilter(const wl_client* client,const wl_global* g,void* context){
        auto* portal=static_cast<Portal*>(context);
        const char* name=wl_global_get_interface(g)->name;
        if(!strcmp(name,"wl_seat"))
            return (g==portal->framedSeat)!=isSatellite(client);
        if(portal->dataDevice.global() && !strcmp(name,"wl_data_device_manager"))
            return g==portal->dataDevice.global();
        return true;
    }
    static void bindSeat(wl_client* client,void* context,uint32_t version,uint32_t id){
        auto* resource=QWaylandSeatPrivate::get(static_cast<Portal*>(context)->seat)->add(client,id,int(version));
        // Qt 6.4 sends only capabilities. Newer clients wait for the
        // required seat name before requesting a pointer and keyboard.
#if QT_VERSION < QT_VERSION_CHECK(6,5,0)
        if(resource && resource->handle && version>=WL_SEAT_NAME_SINCE_VERSION)
            wl_seat_send_name(resource->handle,"seat0");
#else
        Q_UNUSED(resource);
#endif
    }
    // Qt's pointer implementation lacks frame boundaries as well. Finish
    // the departing client's leave even when the new focus is null.
    using PointerResource=QtWaylandServer::wl_pointer::Resource;
    // Qt 6.4's focusResource() assumes the focused client has a pointer.
    // Clients can map surfaces before binding one, or release it while the
    // cursor is still over a view. Look up the current binding for each event.
    PointerResource* pointerTarget()const{
        auto* view=seat->mouseFocus();
        auto* surface=view?view->surface():nullptr;
        auto* device=seat->pointer();
        if(!surface || !surface->resource() || !device)return nullptr;
        auto* client=surface->waylandClient();
        if(!client)return nullptr;
        auto* priv=static_cast<QWaylandPointerPrivate*>(QObjectPrivate::get(device));
        return priv->resourceMap().value(client,nullptr);
    }
    PointerResource* frameTarget()const{
        return framedSeat?pointerTarget():nullptr;
    }
    static void pointerFrame(PointerResource* focus){
        if(!focus || !focus->object())return;
        const auto resources=focus->object()->resourceMap();
        auto range=resources.equal_range(focus->client());
        for(auto it=range.first;it!=range.second;++it)
            if(it.value()->version()>=WL_POINTER_FRAME_SINCE_VERSION)
                wl_pointer_send_frame(it.value()->handle);
    }
    void clearPointerFocus(){
        hiddenPointer.clear();
        imagePointer.clear();
        auto* previous=frameTarget();
        seat->setMouseFocus(nullptr);
        pointerFrame(previous);
    }
    void pointerMove(QWaylandView* view,const QPointF& local,const QPointF& output){
        auto* previous=frameTarget();
        seat->sendMouseMoveEvent(view,local,output);
        auto* current=frameTarget();
        if(previous && (!current || previous->client()!=current->client()))pointerFrame(previous);
        pointerFrame(current);
    }
    void pointerButton(bool down,Qt::MouseButton button){
        if(down)seat->sendMousePressEvent(button);
        else seat->sendMouseReleaseEvent(button);
        pointerFrame(frameTarget());
    }
    std::map<int,Window> windows;
    std::set<int> keys,buttons;
    // Qt 6.4 leaves origin() set after cancelDrag(). Track a real start
    // and the optional wl_data_source separately. Never drop on a stale
    // destination, or send cancellation to a client that has disconnected.
    struct WatchedResource : wl_listener {
        wl_resource* handle=nullptr;
        bool supplied=false;
        void clear(){
            if(handle)wl_list_remove(&link);
            handle=nullptr;supplied=false;
        }
        void set(wl_resource* r){
            clear();
            handle=r;supplied=r!=nullptr;
            if(!handle)return;
            notify=[](wl_listener* l,void*){
                wl_list_remove(&l->link);
                static_cast<WatchedResource*>(l)->handle=nullptr;
            };
            wl_resource_add_destroy_listener(handle,this);
        }
    } hiddenPointer, imagePointer;
    uint32_t enterSerial=0;
    enum class CursorMode { Normal, Camera, Confined, Hidden, Image };
    struct CursorState {
        int id=0;
        CursorMode mode=CursorMode::Normal;
        QPointF position;
        QSize size;
        QByteArray png;
        bool operator==(const CursorState&) const=default;
    } sentCursor;
    // The focused client's own pointer image. A later commit to the same
    // surface (an animated or late-loading cursor) replaces it.
    QWaylandView cursorView;
    QPoint cursorHotspot;
    QByteArray cursorPng;
    bool cursorAllowed=false;
    void readCursorImage(){
        if(!cursorView.surface() || !cursorView.advance())return;
        cursorPng.clear();
        const auto ref=cursorView.currentBuffer();
        if(!ref.hasBuffer() || ref.isDestroyed() || !ref.isSharedMemory())return;
        auto* shm=wl_shm_buffer_get(ref.wl_buffer());
        if(!shm || ref.size().isEmpty() || ref.size().width()>128 || ref.size().height()>128)return;
        wl_shm_buffer_begin_access(shm);
        QBuffer out(&cursorPng);
        if(!ref.image().save(&out,"PNG"))cursorPng.clear();
        wl_shm_buffer_end_access(shm);
    }
    uint32_t cursorRevision=0, cursorTime=0;
    void updateCursor(){
        // A lock consumes deltas. Confinement also uses the raw input path,
        // but the menu still needs a native pointer at its clipped position.
        CursorState state;
        if(imagePointer.handle)readCursorImage();
        else if(cursorView.surface()){
            cursorView.setSurface(nullptr);
            cursorPng.clear();
        }
        auto i=windows.find(mouse);
        if(mouse && keyboard && i!=windows.end() && keyboard==root(mouse) &&
           i->second.published && !windows.at(keyboard).minimized &&
           i->second.view && seat->mouseFocus()==i->second.view){
            if(pointer.cameraLocked()){
                state.mode=CursorMode::Camera;
                // A hide belonging to the camera cannot outlive its lock.
                hiddenPointer.clear();
            }else if(hiddenPointer.handle)state.mode=CursorMode::Hidden;
            else if(pointer.captured()){
                state.mode=CursorMode::Confined;
                state.position=pointerPosition;
                state.size=i->second.destination;
            }
            if(state.mode!=CursorMode::Normal)state.id=mouse;
        }
        // Menus and unfocused windows show their pointer image too.
        auto* image=cursorView.surface();
        if(!state.id && imagePointer.handle && image && !cursorPng.isEmpty() &&
           mouse && i!=windows.end() && i->second.published && seat->mouseFocus()==i->second.view &&
           i->second.surface && image->waylandClient()==i->second.surface->waylandClient())
            state={mouse,CursorMode::Image,cursorHotspot,image->destinationSize(),cursorPng};
        if(!state.id){
            if(sentCursor.id && (unlinkat(bridge,"cursor.json",0)==0 || errno==ENOENT))
                sentCursor={};
            return;
        }
        // Coalesce mouse reports at display cadence. Renew a stationary
        // lease independently of frame commits so a dead portal fails open.
        const uint32_t now=comp.currentTimeMsecs();
        // An image needs no lease: AppKit drops it when the pointer leaves.
        if(state==sentCursor && (state.mode==CursorMode::Image || now-cursorTime<250))return;
        const char* mode=state.mode==CursorMode::Camera?"camera":
                         state.mode==CursorMode::Hidden?"hidden":
                         state.mode==CursorMode::Image?"image":"confined";
        if(!++cursorRevision)++cursorRevision;
        QJsonObject obj{{"id",state.id},{"session",qint64(gpu.session)},
                        {"revision",qint64(cursorRevision)},{"mode",QLatin1String(mode)}};
        if(state.mode==CursorMode::Image)obj["png"]=QString::fromLatin1(state.png.toBase64());
        if(state.mode==CursorMode::Confined || state.mode==CursorMode::Image){
            obj["x"]=state.position.x();obj["y"]=state.position.y();
            obj["width"]=state.size.width();obj["height"]=state.size.height();
        }
        if(publish(bridge,"cursor.json",QJsonDocument(obj).toJson(QJsonDocument::Compact))){
            sentCursor=state;cursorTime=now;
        }
    }
    // Qt 6.4 implements only the v4 seat requests. Release v5 seat
    // resources after dispatch, never while a logger is inspecting them.
    // If the client disconnects first, cancel the pending idle callback.
    struct SeatRelease : wl_listener {
        wl_resource* seat;
        wl_event_source* idle;
        static void schedule(wl_display* display,wl_resource* seat){
            auto* item=new SeatRelease;
            item->seat=seat;
            item->notify=[](wl_listener* listener,void*){
                auto* item=static_cast<SeatRelease*>(listener);
                wl_list_remove(&item->link);
                wl_event_source_remove(item->idle);
                delete item;
            };
            item->idle=wl_event_loop_add_idle(wl_display_get_event_loop(display),[](void* p){
                auto* item=static_cast<SeatRelease*>(p);
                wl_list_remove(&item->link);
                wl_resource_destroy(item->seat);
                delete item;
            },item);
            if(!item->idle){delete item;return;}
            wl_resource_add_destroy_listener(seat,item);
        }
    };
    wl_protocol_logger* inputLogger=nullptr;
    bool pointerRebound=false;
    static void inputRequest(void* ptr,wl_protocol_logger_type dir,const wl_protocol_logger_message* msg){
        auto* portal=static_cast<Portal*>(ptr);
        if(dir!=WL_PROTOCOL_LOGGER_REQUEST){
            if(msg->message_opcode==WL_POINTER_ENTER && msg->arguments_count==4 &&
               !strcmp(wl_resource_get_class(msg->resource),"wl_pointer")){
                portal->enterSerial=msg->arguments[0].u;
                portal->hiddenPointer.clear();
                portal->imagePointer.clear();
            }
            return;
        }
        if(msg->arguments_count==0 && !strcmp(msg->message->name,"commit") &&
           !strcmp(wl_resource_get_class(msg->resource),"wl_surface")){
            portal->presentation.commit(msg->resource);
            return;
        }
        // A null cursor surface requests software-drawn or invisible input.
        // Never let another client or an old enter event hide the Mac cursor.
        if(msg->arguments_count==4 && !strcmp(msg->message->name,"set_cursor") &&
           !strcmp(wl_resource_get_class(msg->resource),"wl_pointer")){
            auto* view=portal->seat->mouseFocus();
            portal->cursorAllowed=view && view->surface() && view->surface()->resource() &&
               view->surface()->waylandClient()==wl_resource_get_client(msg->resource) &&
               msg->arguments[0].u==portal->enterSerial;
            if(portal->cursorAllowed){
                portal->hiddenPointer.set(msg->arguments[1].o?nullptr:msg->resource);
                portal->imagePointer.set(msg->arguments[1].o?msg->resource:nullptr);
            }
            return;
        }
        if(!strcmp(msg->message->name,"get_pointer") &&
           !strcmp(wl_resource_get_class(msg->resource),"wl_seat")){
            auto* view=portal->seat->mouseFocus();
            if(view && view->surface() && view->surface()->resource() &&
               view->surface()->waylandClient()==wl_resource_get_client(msg->resource))
                portal->pointerRebound=true;
            return;
        }
        if(!strcmp(msg->message->name,"grab") &&
           !strcmp(wl_resource_get_class(msg->resource),"xdg_popup")){
            for(auto& [id,w]:portal->windows){
                if(!w.popup)continue;
                auto* r=QWaylandXdgPopupPrivate::get(w.popup)->resource();
                if(r && r->handle==msg->resource){w.popupGrab=true;break;}
            }
            return;
        }
        if(portal->framedSeat && msg->arguments_count==0 &&
           !strcmp(msg->message->name,"release") && !strcmp(wl_resource_get_class(msg->resource),"wl_seat")){
            SeatRelease::schedule(portal->comp.display(),msg->resource);
            return;
        }
    }
    void dragTo(QWaylandSurface* target,const QPointF& pt,bool drop){
        dataDevice.dragTo(target,pt,drop);
    }
    void cancelDrag(){
        dataDevice.cancelDrag();
    }
    // Wake on atomic file publication when the normal FIFO is unavailable
    // or saturated. Always drain the older FIFO packets before the files.
    int inputWatch=-1,inputTicks=0;
    void watchInput(){
        int fd=inotify_init1(IN_NONBLOCK|IN_CLOEXEC);
        if(fd<0)return;
        auto path=QByteArray("/proc/self/fd/")+QByteArray::number(input);
        if(inotify_add_watch(fd,path.constData(),IN_MOVED_TO|IN_CLOSE_WRITE)<0){close(fd);return;}
        inputWatch=fd;
        auto* n=new QSocketNotifier(fd,QSocketNotifier::Read,this);
        connect(n,&QSocketNotifier::activated,this,[this,n]{
            alignas(inotify_event) char buf[4096];
            const auto used=read(inputWatch,buf,sizeof(buf));
            if(used<0 && (errno==EAGAIN || errno==EINTR))return;
            bool lost=used<=0,ready=false;
            for(ssize_t p=0;p<used;){
                auto* ev=reinterpret_cast<const inotify_event*>(buf+p);
                lost|=ev->mask&(IN_IGNORED|IN_UNMOUNT|IN_Q_OVERFLOW);
                if(ev->len && !strncmp(ev->name,"in-",3))ready=true;
                p+=sizeof(*ev)+ev->len;
            }
            if(lost){n->setEnabled(false);close(inputWatch);inputWatch=-1;}
            if(lost || ready){readEvents();readInput();wl_display_flush_clients(comp.display());}
        });
    }
    SurfacePacing pacing;
    QWaylandSurface* deferredSurface(unsigned hz){
        if(!pacing.enabled())return nullptr;
        if(windows.size()==1){
            auto& w=windows.begin()->second;
            auto* s=w.surface.data();
            if(s && s->hasContent() && w.published && w.id==keyboard && !w.minimized &&
               w.top && !w.top->parentToplevel() && !w.popup && !w.container &&
               s->primaryView()==w.view && w.view && w.view->output()==output &&
               qint64(w.size.width())*w.size.height()*3>=qint64(screenSize.width())*screenSize.height()){
                const bool pending=!QWaylandSurfacePrivate::get(s)->frameCallbacks.isEmpty();
                return pacing.defer(w.id,w.seq,w.commits,pending,hz) ? s : nullptr;
            }
        }
        pacing.defer(0,0,0,false,hz);
        return nullptr;
    }
    QTimer tick;
    int frameClock=-1;
    QSocketNotifier* frameNotifier=nullptr;
    uint64_t pumpTick=0;
    QElapsedTimer lastPointer;
    xkb_state* state=nullptr;
    Portal(int b,int in,QSize wh,QSize screen,int hz):bridge(b),input(in),target(wh) {
        comp.setSocketName("tuxintosh-0");
        comp.setUseHardwareIntegrationExtension(false);
        comp.create();
        if(!comp.isCreated() || comp.socketName()!="tuxintosh-0")qFatal("Wayland server unavailable");
        gpu.initialize(comp);
        if(gpu.readySocket()>=0){
            auto* n=new QSocketNotifier(gpu.readySocket(),QSocketNotifier::Read,this);
            connect(n,&QSocketNotifier::activated,this,[this]{readGpu();});
        }
        seat=comp.defaultSeat();
        // Qt still advertises v4 seat and v1 data_device_manager as of 6.12.
        framedSeat=wl_global_create(comp.display(),&wl_seat_interface,5,this,bindSeat);
        dataDevice.setup(&comp,[this](QWaylandSurface* origin){
            const int owner=ownerOf(surfaceId(origin));
            return owner && owner==ownerOf(mouse) && buttons.count(272);
        },[this](wl_client* client,wl_resource* source,const std::vector<QByteArray>& mimes){
            selection.onSelection(client,source,mimes);
        });
        if(framedSeat || dataDevice.global())wl_display_set_global_filter(comp.display(),seatFilter,this);
        // Emitted while dispatching the request inputRequest() just checked.
        connect(seat,&QWaylandSeat::cursorSurfaceRequest,this,[this](QWaylandSurface* s,int x,int y){
            if(!cursorAllowed)return;
            cursorAllowed=false;
            cursorHotspot={x,y};
            if(s==cursorView.surface())return;
            cursorPng.clear();
            cursorView.setSurface(s);
        });
        inputLogger=wl_display_add_protocol_logger(comp.display(),inputRequest,this);
        // The compositor is offscreen. There is no parent QPA keyboard event
        // loop to update the modifier state when an evdev event is injected.
        const auto layout=qgetenv("TUXINTOSH_LAYOUT").isEmpty()?QByteArray("us"):qgetenv("TUXINTOSH_LAYOUT");
        seat->keymap()->setLayout(QString::fromLatin1(layout));
        xkb_rule_names names{};
        names.layout=layout.constData();
        auto* ctx=xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        auto* keymap=ctx?xkb_keymap_new_from_names(ctx,&names,XKB_KEYMAP_COMPILE_NO_FLAGS):nullptr;
        state=keymap?xkb_state_new(keymap):nullptr;
        if(!state)qFatal("Cannot load Wayland keyboard layout");
        xkb_keymap_unref(keymap);
        xkb_context_unref(ctx);
        auto* shell=new QWaylandXdgShell(&comp);
        if(!shell->isInitialized())shell->initialize();
        auto* viewporter=new QWaylandViewporter(&comp);
        if(!viewporter->isInitialized())viewporter->initialize();
        auto* deco=new QWaylandXdgDecorationManagerV1;
        deco->setParent(&comp);
        deco->setExtensionContainer(&comp);
        deco->setPreferredMode(Top::ServerSideDecoration);
        if(!deco->isInitialized())deco->initialize();
        output=new QWaylandOutput(&comp,nullptr);
        output->setManufacturer("Tuxintosh");
        output->setModel("Application output");
        output->setSizeFollowsWindow(false);
        screen=screen.expandedTo(target);screenSize=screen;
        output->setPhysicalSize(QSize(screen.width()*254/960,screen.height()*254/960));
        QWaylandOutputMode mode(screen,hz*1000);
        output->addMode(mode,true);output->setCurrentMode(mode);
        output->setScaleFactor(1);
        comp.setDefaultOutput(output);
        cursorView.setOutput(output);
        connect(shell,&QWaylandXdgShell::toplevelCreated,this,[this](Top* t,QWaylandXdgSurface* x){
            const int id=next++;
            auto& w=windows[id];
            w.id=id;w.xdg=x;w.top=t;w.surface=x->surface();w.prefix="win-"+QByteArray::number(id);
            w.view=new QWaylandView(nullptr,this);
            w.view->setOutput(output);w.view->setSurface(w.surface);w.view->setPrimary();
            w.satellite=isSatellite(w.surface->waylandClient());
            auto meta=[this,id]{auto it=windows.find(id);if(it!=windows.end())it->second.metadata=true;};
            connect(t,&Top::titleChanged,this,meta);
            connect(t,&Top::parentToplevelChanged,this,meta);
            connect(t,&Top::decorationModeChanged,this,meta);
            connect(t,&Top::minSizeChanged,this,meta);
            connect(t,&Top::maxSizeChanged,this,meta);
            connect(x,&QWaylandXdgSurface::windowGeometryChanged,this,meta);
            connect(t,&Top::setFullscreen,this,[this,id]{setMode(id,true,true);});
            connect(t,&Top::unsetFullscreen,this,[this,id]{setMode(id,true,false);});
            connect(t,&Top::setMaximized,this,[this,id]{setMode(id,false,true);});
            connect(t,&Top::unsetMaximized,this,[this,id]{setMode(id,false,false);});
            connect(t,&Top::setMinimized,this,[this,id]{
                auto i=windows.find(id);if(i==windows.end())return;
                auto& w=i->second;
                w.minimize=Window::nextRevision(w.visibilityRevision);w.metadata=true;
            });
            connect(t,&Top::startMove,this,[this,id](QWaylandSeat* s){
                auto i=windows.find(id);if(i==windows.end() || mouse!=id || seat!=s || !buttons.count(272))return;
                ++i->second.drag;i->second.metadata=true;
            });
            connect(t,&Top::startResize,this,[this,id](QWaylandSeat* s,Qt::Edges edges){
                auto i=windows.find(id);if(i==windows.end() || mouse!=id || seat!=s || !buttons.count(272))return;
                ++i->second.adjust;i->second.edges=int(edges);i->second.metadata=true;
            });
            connect(t,&Top::appIdChanged,this,meta);
            connect(t,&QObject::destroyed,this,[this,id]{remove(id);});
            attachChildren(w);
            // QWaylandOutput sends its own wl_surface.enter when the primary view maps.
            // X11 clients have already chosen their window size. A nonzero
            // initial xdg configure makes the satellite resize an existing
            // drawable to the portal default (even before it is mapped).
            configure(w,w.satellite ? QSize(0,0) : target);
            fprintf(stderr,"wayland toplevel %d created\n",id);
        });
        connect(shell,&QWaylandXdgShell::popupCreated,this,[this](QWaylandXdgPopup* p,QWaylandXdgSurface* x){
            const int id=next++;
            auto& w=windows[id];
            w.id=id;w.xdg=x;w.popup=p;w.surface=x->surface();w.prefix="win-"+QByteArray::number(id);
            w.view=new QWaylandView(nullptr,this);
            w.view->setOutput(output);w.view->setSurface(w.surface);w.view->setPrimary();
            connect(p,&QObject::destroyed,this,[this,id]{remove(id);});
            attachChildren(w);
            auto dirty=[this,id]{
                auto i=windows.find(id);if(i!=windows.end())i->second.metadata=true;
            };
            connect(x,&QWaylandXdgSurface::windowGeometryChanged,this,dirty);
            if(auto* parent=p->parentXdgSurface())
                connect(parent,&QWaylandXdgSurface::windowGeometryChanged,p,dirty);
            connect(p,&QWaylandXdgPopup::configuredGeometryChanged,this,[this,id]{
                auto i=windows.find(id);if(i!=windows.end())i->second.metadata=true;
            });
            p->sendConfigure(QRect(p->unconstrainedPosition(),p->positionerSize()));
        });
        selection.setup(input,[this](wl_client* client){dataDevice.cancelSelectionForClient(client);});
        activation.setup(comp.display(),[this]()->QWaylandSurface*{
            auto i=windows.find(keyboard);return i==windows.end()?nullptr:i->second.surface.data();
        },[this](QWaylandSurface* s){
            auto i=windows.find(surfaceId(s));
            if(i!=windows.end() && i->second.top){auto& w=i->second;w.raised=Window::nextRevision(w.visibilityRevision);w.metadata=true;}
        },[this](QWaylandSurface* s){
            auto i=windows.find(surfaceId(s));
            return i!=windows.end() && i->second.top && i->second.published &&
                   i->second.satellite && i->second.minimized;
        });
        pointer.setup(comp.display(),[this](unsigned id,QPointF pt){
            auto i=windows.find(id);if(i==windows.end() || !i->second.view)return;
            pointerPosition=pt;pointerMove(i->second.view,pt,pt);
        },[this]{pointerFrame(frameTarget());});
        fifo=eventPipe(input);
        watchInput();
        unlinkat(bridge,"cursor.json",0);
        if(fifo>=0){
            auto* n=new QSocketNotifier(fifo,QSocketNotifier::Read,this);
            connect(n,&QSocketNotifier::activated,this,[this]{
                readEvents();wl_display_flush_clients(comp.display());
            });
        }
        const long period=(1000000000L+hz/2)/hz;
        const uint64_t bgStride=std::max<uint64_t>(1,static_cast<uint64_t>((hz+15)/40));
        presentation.setup(comp.display(),output,static_cast<uint32_t>(period));
        // The interval in milliseconds (e.g. 14 for 72 Hz) drifts from the
        // advertised output rate. A periodic monotonic timer keeps its phase
        // through ordinary scheduling jitter, without a polling loop.
        const auto pump=[this,hz,period,bgStride]{
            if(stopping){QCoreApplication::exit(stopping==2?70:0);return;}
            ++pumpTick;
            readEvents();
            // Periodic safety scan, or original per-tick scan if the watch fails.
            if(inputWatch<0 || inputTicks--<=0){readInput();inputTicks=hz-1;}
            pointer.tick();
            const bool active=isActive();
            presentation.setRefresh(static_cast<uint32_t>(active ? period : period*bgStride));
            if(!active && (pumpTick%bgStride)!=0){
                wl_display_flush_clients(comp.display());
                return;
            }
            if(auto* skip=deferredSurface(hz)){
                // Mark callbacks eligible as in QWaylandOutput::frameStarted,
                // except on this one surface. Commits and input are unaffected.
                for(auto* s:comp.surfaces())
                    if(s!=skip && s->primaryView() && s->primaryView()->output()==output)
                        s->frameStarted();
            }else output->frameStarted();
            for(auto& [id,w]:windows){
                const auto sent=w.sent;
                update(w);
                // If another frame arrived after an early transfer, drain
                // the backlog at the output rate until we catch up. The
                // initial mapping alone must not defer the next commit.
                w.sentOnCommit=w.sentOnCommit && w.sent!=sent;
            }
            presentation.present();
            updateCursor();
            output->sendFrameCallbacks();
            presentation.present();
            wl_display_flush_clients(comp.display());
        };
        const auto fallback=[this,hz,pump]{
            if(frameNotifier)frameNotifier->setEnabled(false);
            if(frameClock>=0){close(frameClock);frameClock=-1;}
            tick.setTimerType(Qt::PreciseTimer);
            connect(&tick,&QTimer::timeout,this,pump);
            tick.start(std::max(1,(1000+hz/2)/hz));
        };
        const itimerspec when{{0,period},{0,period}};
        frameClock=timerfd_create(CLOCK_MONOTONIC,TFD_NONBLOCK|TFD_CLOEXEC);
        if(frameClock<0 || timerfd_settime(frameClock,0,&when,nullptr)<0){
            fallback();
        }else{
            frameNotifier=new QSocketNotifier(frameClock,QSocketNotifier::Read,this);
            connect(frameNotifier,&QSocketNotifier::activated,this,[this,pump,fallback,when]{
                uint64_t elapsed;
                ssize_t n;
                do {n=read(frameClock,&elapsed,sizeof elapsed);} while(n<0 && errno==EINTR);
                if(n!=sizeof elapsed){
                    if(n>=0 || errno!=EAGAIN)fallback();
                    return;
                }
                // After a real stall, deliver one callback batch and leave
                // a whole period before the next. Never replay missed ticks.
                if(elapsed>1 && timerfd_settime(frameClock,0,&when,nullptr)<0)fallback();
                pump();
            });
        }
    }
    ~Portal() override {
        if(inputWatch>=0)close(inputWatch);
        if(frameNotifier)frameNotifier->setEnabled(false);
        if(frameClock>=0)close(frameClock);
        tick.stop();
        hiddenPointer.clear();
        imagePointer.clear();
        unlinkat(bridge,"cursor.json",0);
        if(inputLogger)wl_protocol_logger_destroy(inputLogger);
        cancelDrag();
        if(fifo>=0){if(samePipe(fifo,input))unlinkat(input,"events",0);close(fifo);}
        selection.cancel();
        while(!windows.empty())remove(windows.begin()->first);
        wl_display_destroy_clients(comp.display());
        if(framedSeat || dataDevice.global())
            wl_display_set_global_filter(comp.display(),nullptr,nullptr);
        if(framedSeat)wl_global_destroy(framedSeat);
        xkb_state_unref(state);
    }
    int surfaceId(QWaylandSurface* surface)const{
        for(auto& [id,w]:windows)if(surface && w.surface==surface)return id;
        return 0;
    }
    int root(int id)const{
        while(id){
            auto i=windows.find(id);if(i==windows.end())return 0;
            if(!i->second.container)return id;
            id=i->second.container;
        }
        return 0;
    }
    bool isActive()const{
        if(keyboard!=0 || !buttons.empty() || dataDevice.active() || pointer.captured() || pumpTick<60)
            return true;
        if(mouse!=0 && lastPointer.isValid() && lastPointer.elapsed()<500)
            return true;
        for(const auto& [id,w]:windows){
            if(!w.published)return true;
        }
        return false;
    }
    bool early(const Window& w)const{
        if(w.sentOnCommit || w.retry || !isActive())return false;
        if(w.dma)return true;
        // Only a fully mapped, standalone SHM window may publish early.
        // Leave parent/child and popup transactions on the regular tick.
        return windows.size()==1 && w.published && w.top && !w.top->parentToplevel() &&
            !w.metadata && !w.size.isEmpty() && w.surface && w.surface->hasContent() &&
            w.surface->bufferSize()==w.size && w.surface->destinationSize()==w.destination &&
            w.surface->sourceGeometry()==w.source;
    }
    void attachChildren(Window& w){
        const int id=w.id;
        // Dispatch at most one early update. Batches coalesce under Wayland
        // dispatch, and continuous producers fall back to the output clock.
        // Frame callbacks, all input and metadata keep their usual ordering.
        connect(w.surface,&QWaylandSurface::redraw,this,[this,id]{
            auto it=windows.find(id);
            if(it==windows.end())return;
            auto& v=it->second;
            ++v.commits;
            if(v.redrawQueued || !early(v))return;
            v.redrawQueued=true;
            QTimer::singleShot(0,this,[this,id]{
                auto i=windows.find(id);
                if(i==windows.end())return;
                auto& v=i->second;
                v.redrawQueued=false;
                if(!early(v))return;
                const auto sent=v.sent;
                update(v);
                if(v.sent!=sent)v.sentOnCommit=true;
            });
        });
        connect(w.surface,&QWaylandSurface::surfaceDestroyed,this,[this,id]{remove(id);});
        auto attach=[this,id](QWaylandSurface* s){
            if(!s || surfaceId(s) || !windows.count(id))return;
            const int sub=next++;
            auto& v=windows[sub];
            v.id=sub;v.container=id;v.surface=s;v.prefix="win-"+QByteArray::number(sub);
            v.view=new QWaylandView(nullptr,this);v.view->setOutput(output);v.view->setSurface(s);v.view->setPrimary();
            connect(s,&QWaylandSurface::subsurfacePositionChanged,this,[this,sub](QPoint pos){
                auto i=windows.find(sub);if(i==windows.end())return;
                i->second.position=pos;i->second.metadata=true;
            });
            connect(s,&QWaylandSurface::parentChanged,this,[this,sub,id](QWaylandSurface* parent,QWaylandSurface*){
                if(surfaceId(parent)!=id)remove(sub);
            });
            auto stack=[this,sub](QWaylandSurface* sibling,bool above){
                auto i=windows.find(sub);if(i==windows.end())return;
                auto& child=i->second;
                child.sibling=surfaceId(sibling);child.above=above;child.metadata=true;++child.stackRevision;
            };
            connect(s,&QWaylandSurface::subsurfacePlaceAbove,this,[stack](QWaylandSurface* sibling){stack(sibling,true);});
            connect(s,&QWaylandSurface::subsurfacePlaceBelow,this,[stack](QWaylandSurface* sibling){stack(sibling,false);});
            attachChildren(v);
        };
        connect(w.surface,&QWaylandSurface::childAdded,this,attach);
        for(auto& child:QWaylandSurfacePrivate::get(w.surface)->subsurfaceChildren)attach(child);
    }
    void readGpu(){
        gpu.poll([this](int id,uint32_t seq,const auto& frame){
            auto it=windows.find(id);
            if(it==windows.end() || seq<=it->second.seq)return;
            auto& w=it->second;
            if(!w.surface || (!w.xdg && !w.container) || !w.surface->hasContent())return;
            w.seq=seq;w.dma=true;w.size=frame.size;w.destination=frame.destination;
            w.source=frame.source;w.opaque=frame.opaque;
            describe(w);
        });
        if(stopping)QCoreApplication::exit(70);
    }
    void unpublish(Window& w, bool destroying=false) {
        dataDevice.surfaceUnpublished(w.surface);
        presentation.discardSurface(w.surface);
        w.dismissed=false;
        if(mouse==w.id){releaseButtons();clearPointerFocus();mouse=0;pointer.focus(0,nullptr,{});}
        // A client can destroy its focused surface before its xdg role is
        // gone. The Qt wrapper may still exist after its Wayland resource
        // is dead. Release the seat, but never reconfigure that dead role.
        if(keyboard==w.id)focus(0,!destroying);
        if(w.sent){
            gpu.retire(w.id);
            w.seq=w.sent; // ignore acknowledgements issued before the unmap
            w.size=QSize();
        }
        if(!w.published)return;
        // A null buffer unmaps the toplevel. Never replay old actions on
        // its next map, even if the new buffer arrives in this frame.
        activation.restored(w.surface);
        w.minimize=w.raised=w.drag=w.adjust=0;w.minimized=false;
        w.full=w.maximized=false;Window::nextRevision(w.modeRevision);
        unlinkat(bridge,(w.prefix+".json").constData(),0);
        unlinkat(bridge,(w.prefix+".bgra").constData(),0);
        w.published=false;
    }
    void remove(int id) {
        auto i=windows.find(id);if(i==windows.end())return;
        auto& w=i->second;
        std::vector<int> children;
        for(auto& [sub,x]:windows)if(x.container==id)children.push_back(sub);
        for(auto sub:children)remove(sub);
        unpublish(w,true);
        presentation.discardSurface(w.surface);
        if(w.view) {w.view->setSurface(nullptr);w.view->deleteLater();}
        windows.erase(i);
        fprintf(stderr,"wayland toplevel %d removed\n",id);
    }
    int parent(const Window& w)const{
        if(w.container)return w.container;
        auto* x=w.popup?w.popup->parentXdgSurface():(w.top && w.top->parentToplevel()?w.top->parentToplevel()->xdgSurface():nullptr);
        if(x)for(auto& [id,v]:windows)if(v.xdg==x)return id;
        return 0;
    }
    // Resolve popup ancestry separately from subsurface ownership. A dialog
    // with a transient parent is still its own keyboard/activation root.
    int ownerOf(int id)const {
        for(size_t depth=0;id && depth<windows.size();++depth) {
            auto it=windows.find(id);
            if(it==windows.end())return 0;
            const auto& w=it->second;
            if(w.top)return id;
            id=parent(w);
        }
        return 0;
    }
    bool dismiss(Window& w){
        if(!w.popup || !w.published || w.dismissed)return false;
        // Non-grabbing tooltips and tab hover cards (e.g. Chromium/Brave) must
        // dismiss without swallowing clicks intended for their owner window.
        const bool interactive=w.popupGrab && w.surface &&
            !QWaylandSurfacePrivate::get(w.surface)->inputRegion.isEmpty();
        w.dismissed=true;
        w.popup->sendPopupDone();
        return interactive;
    }
    void setMode(int id,bool fullscreen,bool on){
        auto i=windows.find(id);
        if(i==windows.end() || !i->second.top)return;
        auto& w=i->second;
        auto& value=fullscreen?w.full:w.maximized;
        // Distinguish client intent from a delayed AppKit transition. Even
        // redundant xdg requests need configure replies and a revision.
        Window::nextRevision(w.modeRevision);
        w.metadata=true;
        if(value==on){configure(w,w.configured);return;}
        if(!w.full && !w.maximized)w.normal=w.configured;
        value=on;
        configure(w,w.full || w.maximized ? screenSize : w.normal);
    }
    void configure(Window& w,const QSize& sz) {
        if(!w.top)return;
        QList<Top::State> states;
        if(keyboard==w.id && !w.minimized)states.append(Top::ActivatedState);
        // Only the paired satellite understands suspended on Qt 6.4's
        // older shell. Keep its X window mapped so AppKit can restore it.
        if(w.minimized && w.satellite)states.append(static_cast<Top::State>(9));
        if(w.full)states.append(Top::FullscreenState);
        else if(w.maximized)states.append(Top::MaximizedState);
        w.configured=sz;
        w.top->sendConfigure(sz,states);
    }
    void modifiers(){
        auto* target=seat->keyboard()->focusClient();
        if(!target)return;
        struct Mods {uint32_t serial,depressed,latched,locked,group;};
        Mods mods{comp.nextSerial(),xkb_state_serialize_mods(state,XKB_STATE_MODS_DEPRESSED),
            xkb_state_serialize_mods(state,XKB_STATE_MODS_LATCHED),
            xkb_state_serialize_mods(state,XKB_STATE_MODS_LOCKED),
            xkb_state_serialize_layout(state,XKB_STATE_LAYOUT_EFFECTIVE)};
        wl_client_for_each_resource(target->client(),[](wl_resource* r,void* raw){
            const auto& m=*static_cast<Mods*>(raw);
            if(!strcmp(wl_resource_get_class(r),"wl_keyboard"))
                wl_keyboard_send_modifiers(r,m.serial,m.depressed,m.latched,m.locked,m.group);
            return WL_ITERATOR_CONTINUE;
        },&mods);
    }
    void key(int k,bool down){
        if(down)seat->sendKeyPressEvent(k+8);
        else seat->sendKeyReleaseEvent(k+8);
        if(xkb_state_update_key(state,k+8,down?XKB_KEY_DOWN:XKB_KEY_UP)&
                (XKB_STATE_MODS_DEPRESSED|XKB_STATE_MODS_LATCHED|XKB_STATE_MODS_LOCKED|XKB_STATE_LAYOUT_EFFECTIVE))
            modifiers();
    }
    void focus(int id, bool configurePrevious=true) {
        auto* target=id ? windows.at(id).surface.data() : nullptr;
        if(keyboard==id && seat->keyboardFocus()==target)return;
        selection.setFocused(target,uint32_t(id));activation.cancel();
        for(int k:keys)key(k,false);
        keys.clear();
        int old=keyboard;
        // Key-window notifications can arrive in either order. End the old
        // implicit grab even when the new window gains focus before its
        // predecessor receives resignKey. Never release into the new view.
        if(old && old!=id && (ownerOf(mouse)==old || !mouse)){
            // A drag can outlive the pointer button when a native panel
            // takes focus. Never let it consume the next app's input.
            releaseButtons();clearPointerFocus();mouse=0;
        }
        pacing.revoke();
        keyboard=id;
        if(configurePrevious && old && windows.count(old))configure(windows.at(old),windows.at(old).configured);
        if(id)configure(windows.at(id),windows.at(id).configured);
        syncPointer();
        seat->setKeyboardFocus(target);
        if(id)modifiers();
    }
    void syncPointer(){
        if(mouse && keyboard==root(mouse) && windows.count(mouse))pointer.focus(mouse,windows.at(mouse).surface,pointerPosition);
        else pointer.focus(0,nullptr,{});
    }
    void releaseButtons() {
        cancelDrag();
        for(int b:buttons)pointerButton(false,mapButton(b));
        buttons.clear();
    }
    static Qt::MouseButton mapButton(int code) {
        return code==272?Qt::LeftButton:code==273?Qt::RightButton:code==274?Qt::MiddleButton:code==275?Qt::BackButton:Qt::ForwardButton;
    }
    void update(Window& w) {
        if((!w.container && (!w.xdg || (!w.top && !w.popup))) || !w.surface || !w.view)return;
        const bool changed=w.view->advance();
        if(!w.surface->hasContent()){if(w.published || w.sent>w.seq)unpublish(w);return;}
        if(!changed && w.published && !w.metadata && !w.retry)return;
        if(changed || !w.sent || w.retry) {
            const auto ref=w.view->currentBuffer();
            if(!ref.hasBuffer() || ref.isDestroyed() || !ref.wl_buffer())return;
            if(auto* b=gpu.get(ref.wl_buffer())) {
                if(w.sent>=UINT32_MAX){stopping=2;return;}
                if(!gpu.send(*b,ref,w.id,uint32_t(w.sent+1),w.surface)){w.retry=true;return;}
                w.retry=false;
                if(!w.published)fprintf(stderr,"dma: win=%d %dx%d format=%08x modifier=%016lx flags=%u\n",
                    w.id,b->size().width(),b->size().height(),b->frame.format,b->frame.mod,b->frame.flags);
                ++w.sent;
                if(!w.metadata || w.size.isEmpty())return;
            } else {
                if(!ref.isSharedMemory())return;
                wl_shm_buffer* shm=wl_shm_buffer_get(ref.wl_buffer());
                if(!shm)return;
                const int width=wl_shm_buffer_get_width(shm),height=wl_shm_buffer_get_height(shm);
                const int stride=wl_shm_buffer_get_stride(shm);
                const uint32_t fmt=wl_shm_buffer_get_format(shm);
                if(width<1 || height<1 || width>4096 || height>4096 || stride<4*width ||
                   (fmt!=WL_SHM_FORMAT_XRGB8888 && fmt!=WL_SHM_FORMAT_ARGB8888))return;
                const bool opaque=fmt==WL_SHM_FORMAT_XRGB8888 || w.surface->isOpaque();
                wl_shm_buffer_begin_access(shm);
                const auto* bits=static_cast<const char*>(wl_shm_buffer_get_data(shm));
                bool ok;
                if(!opaque && stride==width*4){
                    // publish() is synchronous. Keep the SHM access guard in
                    // force until the last byte is written, retaining no view.
                    ok=publish(bridge,w.prefix+".bgra",QByteArray::fromRawData(bits,width*height*4),&w.shmInode);
                }else{
                    QByteArray image(width*height*4,Qt::Uninitialized);
                    for(int y=0;y<height;++y){
                        const auto* src=bits+qsizetype(y)*stride;
                        auto* dst=image.data()+y*width*4;
                        if(!opaque){memcpy(dst,src,width*4);continue;}
                        // Keep the direct-blit fallback opaque too. Fuse alpha
                        // normalization into the copy, including unaligned rows.
                        for(int x=0;x<width;++x){
                            uint32_t pixel;
                            memcpy(&pixel,src+x*4,4);
                            pixel|=0xff000000u;
                            memcpy(dst+x*4,&pixel,4);
                        }
                    }
                    ok=publish(bridge,w.prefix+".bgra",image,&w.shmInode);
                }
                wl_shm_buffer_end_access(shm);
                if(!ok){stopping=2;return;}
                w.size=QSize(width,height);w.dma=false;w.retry=false;w.seq=++w.sent;
                w.destination=w.surface->destinationSize();w.source=w.surface->sourceGeometry();w.opaque=false;
            }
        }
        describe(w);
    }
    void describe(Window& w){
        if(w.size.isEmpty() || (!w.top && !w.popup && !w.container))return;
        const int owner=parent(w);
        const int scale=w.surface->bufferScale();
        const bool passThrough=(w.container || w.popup)
            ? QWaylandSurfacePrivate::get(w.surface)->inputRegion.isEmpty() : false;
        // Zero-allocation JSON fast path: steady-state 160 Hz DMA frames only
        // change "seq", so splice the new integer between cached prefix/suffix.
        if(w.published && !w.metadata && !w.jsonPrefix.isEmpty() &&
           w.top && !w.popup && !w.container &&
           owner==w.cachedOwner && scale==w.cachedScale &&
           w.size==w.cachedSize && w.destination==w.cachedDest &&
           w.source==w.cachedSource && w.opaque==w.cachedOpaque &&
           w.dma==w.cachedDma && passThrough==w.cachedPassThrough){
            QByteArray num=QByteArray::number(w.seq);
            QByteArray out;
            out.reserve(w.jsonPrefix.size()+num.size()+w.jsonSuffix.size());
            out.append(w.jsonPrefix);
            out.append(num);
            out.append(w.jsonSuffix);
            if(!publish(bridge,w.prefix+".json",out)){
                unlinkat(bridge,(w.prefix+".bgra").constData(),0);stopping=2;return;
            }
            return;
        }
        const auto geom=w.xdg?w.xdg->windowGeometry():QRect();
        const bool custom=qgetenv("TUXINTOSH_DECORATIONS")=="client" ||
            (w.top && w.top->decorationMode()==Top::ClientSideDecoration &&
              !geom.isEmpty() && (geom.x()>0 || geom.y()>0) && qgetenv("TUXINTOSH_DECORATIONS")!="native");
        QJsonObject obj{{"session",qint64(gpu.session)},{"id",w.id},{"parent",owner},
                        {"popup",!w.popup.isNull()},{"client_frame",custom},{"fullscreen",w.full},{"maximized",w.maximized},
                        {"mode_revision",w.modeRevision},{"raise",w.raised},{"minimize",w.minimize},{"move",w.drag},{"resize",w.adjust},{"edges",w.edges},
                        {"scale",scale},{"opaque",w.opaque},
                        {"logical_width",w.destination.width()},{"logical_height",w.destination.height()},
                        {"source_x",w.source.x()},{"source_y",w.source.y()},
                        {"source_width",w.source.width()},{"source_height",w.source.height()},
                        {"app_id",w.top?w.top->appId().left(255):QString()},{"title",w.top?w.top->title().left(1024):QString()},
                        {"width",w.size.width()},{"height",w.size.height()},{"seq",w.seq},{"transport",w.dma?"dma":"shm"}};
        // Preserve all 64 bits through JSON, including metadata-only updates.
        if(!w.dma)obj["shm_inode"]=QString::number(qulonglong(w.shmInode));
        if(w.container){
            obj["subsurface"]=true;obj["x"]=w.position.x();obj["y"]=w.position.y();
            obj["sibling"]=w.sibling;obj["above"]=w.above;obj["stack_revision"]=w.stackRevision;
        }
        if(w.container || w.popup || passThrough)
            obj["pass_through"]=passThrough;
        if(w.top){
            obj["min_width"]=w.top->minSize().width();obj["min_height"]=w.top->minSize().height();
            obj["max_width"]=w.top->maxSize().width();obj["max_height"]=w.top->maxSize().height();
        }
        if(w.popup){
            auto offset=w.popup->configuredGeometry().topLeft()-geom.topLeft();
            if(owner && windows.at(owner).xdg)offset+=windows.at(owner).xdg->windowGeometry().topLeft();
            obj["x"]=offset.x();obj["y"]=offset.y();
            obj["pass_through"]=passThrough;
        }
        const QByteArray bytes=QJsonDocument(obj).toJson(QJsonDocument::Compact);
        if(!publish(bridge,w.prefix+".json",bytes)){
            unlinkat(bridge,(w.prefix+".bgra").constData(),0);stopping=2;return;
        }
        if(w.top && !w.popup && !w.container){
            const QByteArray tag="\"seq\":";
            const qsizetype at=bytes.indexOf(tag);
            if(at>=0){
                qsizetype end=at+tag.size();
                while(end<bytes.size() && bytes[end]>='0' && bytes[end]<='9')++end;
                w.jsonPrefix=bytes.left(at+tag.size());
                w.jsonSuffix=bytes.mid(end);
                w.cachedOwner=owner;w.cachedScale=scale;
                w.cachedSize=w.size;w.cachedDest=w.destination;w.cachedSource=w.source;
                w.cachedOpaque=w.opaque;w.cachedDma=w.dma;w.cachedPassThrough=passThrough;
            }
        }
        if(!w.published)fprintf(stderr,"wayland toplevel %d mapped %dx%d\n",w.id,w.size.width(),w.size.height());
        w.published=true;w.metadata=false;
    }
    void sendScroll(Window& w,int x120,int y120) {
        // Qt 6.4 divides angleDelta by 12 using integer arithmetic. Sending
        // 1..11 through its convenience method silently produces a zero axis.
        // Keep the fractional distance in the protocol's signed 24.8 format.
        if(seat->mouseFocus()!=w.view)return;
        auto* ref=pointerTarget();
        auto* client=w.surface->waylandClient();
        if(!ref || !client || ref->client()!=client || !ref->object())return;
        const uint32_t now=comp.currentTimeMsecs();
        const auto resources=ref->object()->resourceMap();
        auto range=resources.equal_range(client);
        for(auto it=range.first;it!=range.second;++it){
            auto* r=it.value()->handle;
            const int v=wl_resource_get_version(r);
            // SDL treats the first XI2 scroll valuator after focus changes as
            // a baseline. Satellite frames each v4 event separately, so a
            // zero-distance sample establishes it without an extra detent.
            if(w.satellite && v<WL_POINTER_FRAME_SINCE_VERSION){
                if(x120)wl_pointer_send_axis(r,now,WL_POINTER_AXIS_HORIZONTAL_SCROLL,0);
                if(y120)wl_pointer_send_axis(r,now,WL_POINTER_AXIS_VERTICAL_SCROLL,0);
            }
            if(v>=WL_POINTER_AXIS_SOURCE_SINCE_VERSION)
                wl_pointer_send_axis_source(r,WL_POINTER_AXIS_SOURCE_WHEEL);
            auto axis=[&](uint32_t id,int amount){
                if(!amount)return;
#ifdef WL_POINTER_AXIS_VALUE120_SINCE_VERSION
                if(v>=WL_POINTER_AXIS_VALUE120_SINCE_VERSION)
                    wl_pointer_send_axis_value120(r,id,-amount);
#endif
                if(v>=WL_POINTER_AXIS_DISCRETE_SINCE_VERSION && v<8 && !(amount%120))
                    wl_pointer_send_axis_discrete(r,id,-amount/120);
                wl_pointer_send_axis(r,now,id,wl_fixed_from_double(-amount/12.0));
            };
            axis(WL_POINTER_AXIS_HORIZONTAL_SCROLL,x120);
            axis(WL_POINTER_AXIS_VERTICAL_SCROLL,y120);
            if(v>=WL_POINTER_FRAME_SINCE_VERSION)wl_pointer_send_frame(r);
        }
    }
    void route(QByteArray line) {
        const auto args=line.simplified().split(' ');
        if(args.size()<2 || args.size()>6)return;
        std::array<int,6> n{};
        for(int i=0;i<args.size();++i) {
            if(i==1)continue;
            const auto& part=args[i];
            const char* end=part.constData()+part.size();
            auto result=std::from_chars(part.constData(),end,n[i]);
            if(result.ec!=std::errc{} || result.ptr!=end)return;
        }
        auto it=windows.find(n[0]);
        if(it==windows.end())return;
        Window& w=it->second;
        if((!w.container && (!w.xdg || (!w.top && !w.popup))) || !w.surface || !w.view)return;
        const auto& op=args[1];
        // Recover a failed GPU draw without reusing an already consumed
        // DMA lease. Ignore stale requests if a newer frame is on its way.
        if(op=="refresh" && args.size()==4){
            if(n[2]>=0 && n[2]<=65535 && n[3]>=0 && n[3]<=65535 &&
               w.dma && w.published && w.seq==w.sent &&
               w.seq==((qint64(n[2])<<16)|n[3]))w.retry=true;
            return;
        }
        if(op=="menu" && args.size()==4 && keyboard==w.id && n[2]>0){
            selection.menu(w.surface,w.id,n[2],n[3]);return;
        }
        if(op=="deliver" && args.size()==3 && keyboard==w.id && n[2]>0){
            selection.deliver(w.id,n[2]);return;
        }
        if(op=="revoke" && args.size()==3 && n[2]>0){
            selection.revoke(w.id,n[2]);return;
        }
        if(op=="copy" && args.size()==3 && keyboard==w.id && n[2]>0){
            selection.arm(w.surface,w.id,n[2]);return;
        }
        if(op=="syncpaste" && args.size()==3 && keyboard==w.id && n[2]>0){
            selection.paste(w.surface,w.id,n[2]);return;
        }
        if(op=="paste" && args.size()==4 && keyboard==w.id && n[2]>0 && (n[3]==0 || n[3]==1)){
            if(!selection.paste(w.surface,w.id,n[2]))return;
            // Long transfers complete after AppKit restored physical Super.
            // Temporarily release it for the synthetic Ctrl+[Shift+]V only.
            for(int meta:{125,126})if(keys.count(meta))key(meta,false);
            bool ctrl=keys.count(29) || keys.count(97),shift=keys.count(42) || keys.count(54);
            if(!ctrl)key(29,true);
            if(n[3] && !shift)key(42,true);
            key(47,true);key(47,false);
            if(n[3] && !shift)key(42,false);
            if(!ctrl)key(29,false);
            for(int meta:{125,126})if(keys.count(meta))key(meta,true);
            return;
        }
        if(op=="close" && args.size()==2){
            if(w.popup)dismiss(w);else if(w.top)w.top->sendClose();
            return;
        }
        if((op=="fullscreen" || op=="maximized") && (args.size()==3 || args.size()==4) &&
           (n[2]==0 || n[2]==1)){
            if(args.size()==3 || n[3]==w.modeRevision)setMode(w.id,op=="fullscreen",n[2]);
            return;
        }
        if(op=="minimized" && w.top && args.size()==3 && (n[2]==0 || n[2]==1)){
            if(w.minimized==bool(n[2]))return;
            w.minimized=bool(n[2]);
            if(!w.minimized)activation.restored(w.surface);
            if(w.minimized && keyboard==w.id)focus(0);
            else configure(w,w.configured);
            if(w.minimized && ownerOf(mouse)==w.id){
                releaseButtons();clearPointerFocus();mouse=0;syncPointer();
            }
            return;
        }
        if(op=="leave" && args.size()==2 && mouse==w.id && buttons.empty() && !pointer.captured()){
            clearPointerFocus();mouse=0;syncPointer();return;
        }
        if(op=="focus" && args.size()==3) {
            if(n[2]==1 && w.top)focus(w.id);
            if(n[2]==0 && keyboard==w.id)focus(0);
            if(n[2]==0 && ownerOf(mouse)==w.id){releaseButtons();clearPointerFocus();mouse=0;syncPointer();}
            return;
        }
        if(op=="buttons-up" && args.size()==2){
            // Physical state from the Mac event, not a simulated release
            // from a different toplevel.
            if(mouse && ownerOf(mouse)==ownerOf(w.id))releaseButtons();
            return;
        }
        if(op=="resize" && args.size()==4 && n[2]>=64 && n[2]<=4096 && n[3]>=32 && n[3]<=4096){
            // AppKit may constrain the initial decorated window to the work
            // area before its asynchronous fullscreen transition finishes.
            // Do not resize a fullscreen swapchain to that transient size.
            // Leaving fullscreen restores normal geometry via setMode().
            if(w.full && QSize(n[2],n[3])!=screenSize)return;
            configure(w,{n[2],n[3]});return;
        }
        if(op=="key" && args.size()==4 && n[2]>0 && n[2]<=255 && (n[3]==0 || n[3]==1)){
            if(n[3]){focus(w.id);activation.gesture();if(keys.insert(n[2]).second)key(n[2],true);}
            else if(keyboard==w.id && keys.erase(n[2]))key(n[2],false);
            return;
        }
        const bool move=op=="move" && args.size()==4;
        const bool button=op=="button" && args.size()==6 && n[2]>=272 && n[2]<=276 && (n[3]==0||n[3]==1);
        // Both paths have the same physical bound. Existing SurfaceHost
        // sends whole detents. Newer peers can preserve 1/120 turns.
        const int units=op=="scroll120" ? 1 : 120;
        const int maxTurn=2400/units;
        const bool scroll=(op=="scroll" || op=="scroll120") && args.size()==6 &&
            n[2]>=-maxTurn && n[2]<=maxTurn && n[3]>=-maxTurn && n[3]<=maxTurn && (n[2] || n[3]);
        if((!move && !button && !scroll) || w.size.isEmpty())return;
        lastPointer.start();
        const int x=n[move?2:4],y=n[move?3:5];
        const bool press=button && n[3];
        if(pointer.captured() && mouse!=w.id &&
           (!windows.count(mouse) || root(mouse)!=root(w.id))){
            if(!windows.count(mouse) || keyboard!=root(mouse))pointer.focus(0,nullptr,{});
            else return;
        }
        // A second down of a held button or a fresh press during an active drag
        // indicates a missing release (menu, tab detach, popup or external picker).
        // Repair the old grab before routing this event so input never freezes.
        if(press && (buttons.count(n[2]) || dataDevice.active()))releaseButtons();
        if(dataDevice.active() && (!buttons.count(272) || !surfaceId(dataDevice.origin())))releaseButtons();
        if(dataDevice.active()){
            if(x>=0 && y>=0 && x<w.size.width() && y<w.size.height()){
                QPointF pt(x*double(w.destination.width())/w.size.width(),y*double(w.destination.height())/w.size.height());
                dragTo(w.surface,pt,button && n[2]==272 && !n[3]);
            }else if(button && n[2]==272 && !n[3])cancelDrag();
            if(button && n[2]==272 && !n[3])releaseButtons();
            return;
        }
        if(!pointer.captured() && (x<0 || x>=w.size.width() || y<0 || y>=w.size.height())){
            // End an implicit button grab even if released outside the window.
            if(button && !n[3] && mouse==w.id && buttons.erase(n[2]))
                pointerButton(false,mapButton(n[2]));
            return;
        }
        // AppKit hit-tests the physical cursor against subviews. The virtual
        // pointer can still belong to another surface in that same window.
        // Keep button and wheel input on the actual grab, never across roots.
        // Clicking a child of a menu is still inside that menu. An ungrabbed
        // tooltip or popover must never consume the owner's next click.
        const int targetRoot=root(w.id);
        if(press && targetRoot && !windows.at(targetRoot).popup){
            const int owner=ownerOf(w.id);
            bool dismissed=false;
            for(auto i=windows.rbegin();i!=windows.rend();++i){
                auto& v=i->second;
                if(v.popup && !v.dismissed && ownerOf(v.id)==owner) dismissed|=dismiss(v);
            }
            if(dismissed)return;
        }
        if(!pointer.captured()){
            if(mouse!=w.id){releaseButtons();mouse=w.id;}
            const QPointF pos{x*double(w.destination.width())/w.size.width(),y*double(w.destination.height())/w.size.height()};
            // Qt may keep the previous view while the client has replaced
            // its wl_pointer, e.g. after dismissing a transient surface.
            if(pointerRebound){
                pointerRebound=false;
                releaseButtons();
                clearPointerFocus();
            }
            if(!scroll || pointerPosition!=pos || seat->mouseFocus()!=w.view) {
                pointerPosition=pos;
                pointerMove(w.view,pointerPosition,pointerPosition);
            }
            syncPointer();
        }
        if(button) {
            if(n[3]){if(int owner=ownerOf(w.id))focus(owner);activation.gesture();if(buttons.insert(n[2]).second)pointerButton(true,mapButton(n[2]));}
            else if(buttons.erase(n[2]))pointerButton(false,mapButton(n[2]));
        }
        if(scroll)sendScroll(pointer.captured()?windows.at(mouse):w,n[2]*units,n[3]*units);
    }
    void readEvents(){
        if(fifo<0)return;
        for(int i=0;i<256;++i){
            char buf[4096];
            auto n=read(fifo,buf,sizeof(buf));
            if(n<=0)break;
            lines.append(buf,n);
            if(lines.size()>131072)break;
        }
        if(lines.isEmpty())return;
        // Coalesce consecutive pointer moves for the same window within a drained
        // batch (prevents 1000 Hz mouse-hover floods from thrashing Chromium/Electron
        // DOM hit-testing and tooltip churn) while preserving exact ordering with
        // clicks, scrolls, keys, leaves, and focus changes.
        QByteArray pendingMove;
        int pendingMoveWin=0;
        auto flushMove=[&]{
            if(!pendingMove.isEmpty()){
                route(pendingMove);
                pendingMove.clear();
                pendingMoveWin=0;
            }
        };
        qsizetype pos=0;
        for(qsizetype end=lines.indexOf('\n',pos);end>=0;end=lines.indexOf('\n',pos)){
            const qsizetype len=end-pos;
            if(len>0 && len<256){
                const QByteArray line=lines.mid(pos,len);
                const qsizetype sp=line.indexOf(' ');
                int winId=0;
                const bool isMove=sp>0 && line.size()>sp+6 &&
                    !memcmp(line.constData()+sp," move ",6) &&
                    std::from_chars(line.constData(),line.constData()+sp,winId).ec==std::errc{};
                if(isMove){
                    if(pendingMoveWin && pendingMoveWin!=winId)flushMove();
                    pendingMoveWin=winId;
                    pendingMove=line;
                }else{
                    flushMove();
                    route(line);
                }
            }
            pos=end+1;
        }
        flushMove();
        if(pos>0)lines.remove(0,pos);
        if(lines.size()>255)lines.clear();
    }
    void readInput() {
        int fd=openat(input,".",O_RDONLY|O_CLOEXEC|O_DIRECTORY);
        if(fd<0)return;
        auto* dir=fdopendir(fd);
        if(!dir){close(fd);return;}
        QList<QByteArray> names;
        while(auto* ent=readdir(dir)){
            QByteArray name(ent->d_name);
            if(name.size()!=13 || !name.startsWith("in-"))continue;
            if(std::all_of(name.begin()+3,name.end(),[](char c){return c>='0'&&c<='9';}))names.append(name);
        }
        closedir(dir);std::sort(names.begin(),names.end());
        for(auto& name:names){
            int f=openat(input,name.constData(),O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
            if(f<0)continue;
            struct stat st{},after{};
            char data[256];
            if(!fstat(f,&st) && S_ISREG(st.st_mode) && st.st_size>0 && st.st_size<256 && st.st_nlink==1 &&
               read(f,data,st.st_size)==st.st_size &&
               !fstatat(input,name.constData(),&after,AT_SYMLINK_NOFOLLOW) &&
               st.st_ino==after.st_ino && st.st_dev==after.st_dev && !unlinkat(input,name.constData(),0)){
                QByteArray line(data,st.st_size);
                if(line.endsWith('\n'))line.chop(1);
                if(!line.contains('\n') && !line.contains('\0'))route(line);
            }
            close(f);
        }
    }
};
int main(int argc,char**argv){
    if(argc!=2)return 64;
    umask(0077);
    const char* runtime=getenv("XDG_RUNTIME_DIR");
    int dir=directory(runtime);
    if(dir<0)return 65;
    struct stat st{};
    if(fstat(dir,&st) || (st.st_mode&0777)!=0700 ||
       !fstatat(dir,"tuxintosh-0",&st,AT_SYMLINK_NOFOLLOW) || errno!=ENOENT)return 66;
    close(dir);
    int bridge=directory(argv[1]);if(bridge<0)return 67;
    if(mkdirat(bridge,"input",0700) && errno!=EEXIST)return 68;
    int in=openat(bridge,"input",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);if(in<0)return 69;
    if(fstat(in,&st) || st.st_uid!=getuid() || (st.st_mode&077))return 69;
    unsetenv("DISPLAY");unsetenv("WAYLAND_DISPLAY");unsetenv("WAYLAND_SOCKET");
    qputenv("QT_QPA_PLATFORM","offscreen");qputenv("QT_QUICK_BACKEND","software");
    qputenv("QT_WAYLAND_IGNORE_BIND_DISPLAY","1");
    QGuiApplication app(argc,argv);
    signal(SIGPIPE,SIG_IGN);signal(SIGINT,stop);signal(SIGTERM,stop);
    const int w=std::clamp(qEnvironmentVariableIntValue("TUXINTOSH_WIDTH")?:840,64,4096);
    const int h=std::clamp(qEnvironmentVariableIntValue("TUXINTOSH_HEIGHT")?:430,32,4096);
    const int sw=std::clamp(qEnvironmentVariableIntValue("TUXINTOSH_SCREEN_WIDTH")?:1184,64,16384);
    const int sh=std::clamp(qEnvironmentVariableIntValue("TUXINTOSH_SCREEN_HEIGHT")?:720,32,16384);
    const int hz=std::clamp(qEnvironmentVariableIntValue("TUXINTOSH_HZ")?:72,10,300);
    int code;
    {
        Portal portal(bridge,in,{w,h},{sw,sh},hz);
        fprintf(stderr,"wayland ready tuxintosh-0\n");
        code=app.exec();
    }
    close(in);close(bridge);return code;
}
