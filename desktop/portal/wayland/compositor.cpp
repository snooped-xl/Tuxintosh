// SPDX-License-Identifier: GPL-3.0-or-later
// Independent Wayland display. Only the buffers committed by its own clients
// are published. No X11, desktop screen capture or existing display connection.
#include <QtGui/QGuiApplication>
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
#include <QtWaylandCompositor/QWaylandKeyboard>
#include <QtWaylandCompositor/QWaylandXdgShell>
#include <QtWaylandCompositor/QWaylandXdgDecorationManagerV1>
#include <QtWaylandCompositor/QWaylandClient>
#include <QtWaylandCompositor/QWaylandKeymap>
#include <wayland-server.h>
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
#include <sys/stat.h>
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
static bool publish(int dir,const QByteArray& name,const QByteArray& bytes) {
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
    const bool readable=fchmod(fd,0644)==0;
    int r=close(fd);
    if(readable && !r && off==bytes.size() && !renameat(dir,tmp.constData(),dir,name.constData()))return true;
    unlinkat(dir,tmp.constData(),0);
    return false;
}
#include "dma.h"
#include "pointer.h"
#include "selection.h"
#include "activation.h"
#include <QtWaylandCompositor/QWaylandDrag>
#include <QtWaylandCompositor/private/qwaylandsurface_p.h>
struct Window {
    int id=0,container=0,sibling=0,stackRevision=0;
    QPoint position;
    bool above=true;
    QPointer<Top> top;
    QPointer<QWaylandXdgPopup> popup;
    QPointer<QWaylandXdgSurface> xdg;
    QSize configured,normal;
    bool full=false,maximized=false;
    int minimize=0,drag=0,adjust=0,edges=0,raised=0;
    QPointer<QWaylandSurface> surface;
    QPointer<QWaylandView> view;
    QSize size,destination;
    QRectF source;
    bool opaque=false;
    QByteArray prefix;
    bool metadata=true, published=false, dma=false, retry=false;
    qint64 seq=0,sent=0;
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
    SelectionBridge selection;
    Activation activation;
    QWaylandOutput* output=nullptr;
    QWaylandSeat* seat=nullptr;
    std::map<int,Window> windows;
    std::set<int> keys,buttons;
    QTimer tick;
    xkb_state* state=nullptr;
    Portal(int b,int in,QSize wh,QSize screen,int hz):bridge(b),input(in),target(wh) {
        comp.setSocketName("apfelkern-0");
        comp.setUseHardwareIntegrationExtension(false);
        comp.create();
        if(!comp.isCreated() || comp.socketName()!="apfelkern-0")qFatal("Wayland server unavailable");
        gpu.initialize(comp);
        if(gpu.readySocket()>=0){
            auto* n=new QSocketNotifier(gpu.readySocket(),QSocketNotifier::Read,this);
            connect(n,&QSocketNotifier::activated,this,[this]{readGpu();});
        }
        seat=comp.defaultSeat();
        // The compositor is offscreen. There is no parent QPA keyboard event
        // loop to update the modifier state when an evdev event is injected.
        const auto layout=qgetenv("APFELKERN_LAYOUT").isEmpty()?QByteArray("us"):qgetenv("APFELKERN_LAYOUT");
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
        output->setManufacturer("Apfelkern");
        output->setModel("Application output");
        output->setSizeFollowsWindow(false);
        screen=screen.expandedTo(target);screenSize=screen;
        output->setPhysicalSize(QSize(screen.width()*254/960,screen.height()*254/960));
        QWaylandOutputMode mode(screen,hz*1000);
        output->addMode(mode,true);output->setCurrentMode(mode);
        output->setScaleFactor(1);
        comp.setDefaultOutput(output);
        connect(shell,&QWaylandXdgShell::toplevelCreated,this,[this](Top* t,QWaylandXdgSurface* x){
            const int id=next++;
            auto& w=windows[id];
            w.id=id;w.xdg=x;w.top=t;w.surface=x->surface();w.prefix="win-"+QByteArray::number(id);
            w.view=new QWaylandView(nullptr,this);
            w.view->setOutput(output);w.view->setSurface(w.surface);w.view->setPrimary();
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
                ++i->second.minimize;i->second.metadata=true;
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
            configure(w,target);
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
            connect(p,&QWaylandXdgPopup::configuredGeometryChanged,this,[this,id]{
                auto i=windows.find(id);if(i!=windows.end())i->second.metadata=true;
            });
            p->sendConfigure(QRect(p->unconstrainedPosition(),p->positionerSize()));
        });
        selection.setup(input);
        activation.setup(comp.display(),[this]()->QWaylandSurface*{
            auto i=windows.find(keyboard);return i==windows.end()?nullptr:i->second.surface.data();
        },[this](QWaylandSurface* s){
            auto i=windows.find(surfaceId(s));
            if(i!=windows.end() && i->second.top){++i->second.raised;i->second.metadata=true;}
        });
        pointer.setup(comp.display(),[this](unsigned id,QPointF pt){
            auto i=windows.find(id);if(i==windows.end() || !i->second.view)return;
            pointerPosition=pt;seat->sendMouseMoveEvent(i->second.view,pt,pt);
        });
        if(!mkfifoat(input,"events",0600)){
            fifo=openat(input,"events",O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_RDWR);
            if(fifo>=0){
                // input/ is 0700 and guest-owned. FIFOs have no owner xattr,
                // so make the guest endpoint writable inside this directory.
                if(fchmod(fifo,0622))qFatal("cannot configure input pipe");
                auto* n=new QSocketNotifier(fifo,QSocketNotifier::Read,this);
                connect(n,&QSocketNotifier::activated,this,[this]{
                    readEvents();wl_display_flush_clients(comp.display());
                });
            }
        }
        tick.setTimerType(Qt::PreciseTimer);
        connect(&tick,&QTimer::timeout,this,[this]{
            if(stopping){QCoreApplication::exit(stopping==2?70:0);return;}
            readEvents();readInput();pointer.tick();
            output->frameStarted();
            for(auto& [id,w]:windows)update(w);
            output->sendFrameCallbacks();
            wl_display_flush_clients(comp.display());
        });
        tick.start(std::max(1,(1000+hz/2)/hz));
    }
    ~Portal() override {
        tick.stop();
        if(fifo>=0){close(fifo);unlinkat(input,"events",0);}
        selection.cancel();
        while(!windows.empty())remove(windows.begin()->first);
        wl_display_destroy_clients(comp.display());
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
    void attachChildren(Window& w){
        const int id=w.id;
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
    void unpublish(Window& w) {
        if(mouse==w.id){releaseButtons();seat->setMouseFocus(nullptr);mouse=0;pointer.focus(0,nullptr,{});}
        if(keyboard==w.id)focus(0);
        if(w.sent){
            gpu.retire(w.id);
            w.seq=w.sent; // ignore acknowledgements issued before the unmap
            w.size=QSize();
        }
        if(!w.published)return;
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
        unpublish(w);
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
    void setMode(int id,bool fullscreen,bool on){
        auto i=windows.find(id);
        if(i==windows.end() || !i->second.top)return;
        auto& w=i->second;
        auto& value=fullscreen?w.full:w.maximized;
        if(value==on)return;
        if(!w.full && !w.maximized)w.normal=w.configured;
        value=on;w.metadata=true;
        configure(w,w.full || w.maximized ? screenSize : w.normal);
    }
    void configure(Window& w,const QSize& sz) {
        if(!w.top)return;
        QList<Top::State> states;
        if(keyboard==w.id)states.append(Top::ActivatedState);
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
    void focus(int id) {
        if(keyboard==id)return;
        selection.cancel();activation.cancel();
        for(int k:keys)key(k,false);
        keys.clear();
        int old=keyboard;
        keyboard=id;
        if(old && windows.count(old))configure(windows.at(old),windows.at(old).configured);
        if(id)configure(windows.at(id),windows.at(id).configured);
        syncPointer();
        seat->setKeyboardFocus(id ? windows.at(id).surface.data() : nullptr);
        if(id)modifiers();
    }
    void syncPointer(){
        if(mouse && keyboard==root(mouse) && windows.count(mouse))pointer.focus(mouse,windows.at(mouse).surface,pointerPosition);
        else pointer.focus(0,nullptr,{});
    }
    void releaseButtons() {
        for(int b:buttons)seat->sendMouseReleaseEvent(mapButton(b));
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
                QByteArray image(width*height*4,Qt::Uninitialized);
                wl_shm_buffer_begin_access(shm);
                const auto* bits=static_cast<const char*>(wl_shm_buffer_get_data(shm));
                for(int y=0;y<height;++y)memcpy(image.data()+y*width*4,bits+qsizetype(y)*stride,width*4);
                wl_shm_buffer_end_access(shm);
                if(fmt==WL_SHM_FORMAT_XRGB8888 || w.surface->isOpaque()) {
                    char* p=image.data();
                    for(qsizetype i=3;i<image.size();i+=4)p[i]=char(255);
                }
                if(!publish(bridge,w.prefix+".bgra",image)){stopping=2;return;}
                w.size=QSize(width,height);w.dma=false;w.retry=false;w.seq=++w.sent;
                w.destination=w.surface->destinationSize();w.source=w.surface->sourceGeometry();w.opaque=false;
            }
        }
        describe(w);
    }
    void describe(Window& w){
        if(w.size.isEmpty() || (!w.top && !w.popup && !w.container))return;
        const int owner=parent(w);
        const auto geom=w.xdg?w.xdg->windowGeometry():QRect();
        const bool custom=qgetenv("APFELKERN_DECORATIONS")=="client" ||
            (w.top && w.top->decorationMode()==Top::ClientSideDecoration &&
              !geom.isEmpty() && (geom.x()>0 || geom.y()>0) && qgetenv("APFELKERN_DECORATIONS")!="native");
        QJsonObject obj{{"session",qint64(gpu.session)},{"id",w.id},{"parent",owner},
                        {"popup",!w.popup.isNull()},{"client_frame",custom},{"fullscreen",w.full},{"maximized",w.maximized},
                        {"raise",w.raised},{"minimize",w.minimize},{"move",w.drag},{"resize",w.adjust},{"edges",w.edges},
                        {"scale",w.surface->bufferScale()},{"opaque",w.opaque},
                        {"logical_width",w.destination.width()},{"logical_height",w.destination.height()},
                        {"source_x",w.source.x()},{"source_y",w.source.y()},
                        {"source_width",w.source.width()},{"source_height",w.source.height()},
                        {"app_id",w.top?w.top->appId().left(255):QString()},{"title",w.top?w.top->title().left(1024):QString()},
                        {"width",w.size.width()},{"height",w.size.height()},{"seq",w.seq},{"transport",w.dma?"dma":"shm"}};
        if(w.container){
            obj["subsurface"]=true;obj["x"]=w.position.x();obj["y"]=w.position.y();
            obj["sibling"]=w.sibling;obj["above"]=w.above;obj["stack_revision"]=w.stackRevision;
            obj["pass_through"]=QWaylandSurfacePrivate::get(w.surface)->inputRegion.isEmpty();
        }
        if(w.top){
            obj["min_width"]=w.top->minSize().width();obj["min_height"]=w.top->minSize().height();
            obj["max_width"]=w.top->maxSize().width();obj["max_height"]=w.top->maxSize().height();
        }
        if(w.popup){
            auto offset=w.popup->configuredGeometry().topLeft()-geom.topLeft();
            if(owner && windows.at(owner).xdg)offset+=windows.at(owner).xdg->windowGeometry().topLeft();
            obj["x"]=offset.x();obj["y"]=offset.y();
        }
        if(!publish(bridge,w.prefix+".json",QJsonDocument(obj).toJson(QJsonDocument::Compact))){
            unlinkat(bridge,(w.prefix+".bgra").constData(),0);stopping=2;return;
        }
        if(!w.published)fprintf(stderr,"wayland toplevel %d mapped %dx%d\n",w.id,w.size.width(),w.size.height());
        w.published=true;w.metadata=false;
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
        if(op=="copy" && args.size()==3 && keyboard==w.id && n[2]>0){
            selection.arm(w.surface,w.id,n[2]);return;
        }
        if(op=="paste" && args.size()==4 && keyboard==w.id && n[2]>0 && (n[3]==0 || n[3]==1)){
            if(!selection.paste(w.surface,w.id,n[2]))return;
            // Emit the paste shortcut only when the matching offer is ready.
            bool ctrl=keys.count(29) || keys.count(97),shift=keys.count(42) || keys.count(54);
            if(!ctrl)key(29,true);
            if(n[3] && !shift)key(42,true);
            key(47,true);key(47,false);
            if(n[3] && !shift)key(42,false);
            if(!ctrl)key(29,false);
            return;
        }
        if(op=="close" && args.size()==2){
            if(w.popup)w.popup->sendPopupDone();else if(w.top)w.top->sendClose();
            return;
        }
        if((op=="fullscreen" || op=="maximized") && args.size()==3 && (n[2]==0 || n[2]==1)){
            setMode(w.id,op=="fullscreen",n[2]);return;
        }
        if(op=="leave" && args.size()==2 && mouse==w.id && buttons.empty() && !pointer.captured()){
            seat->setMouseFocus(nullptr);mouse=0;syncPointer();return;
        }
        if(op=="focus" && args.size()==3) {
            if(n[2]==1 && w.top)focus(w.id);
            if(n[2]==0 && keyboard==w.id)focus(0);
            if(n[2]==0 && root(mouse)==w.id){releaseButtons();seat->setMouseFocus(nullptr);mouse=0;syncPointer();}
            return;
        }
        if(op=="resize" && args.size()==4 && n[2]>=64 && n[2]<=4096 && n[3]>=32 && n[3]<=4096){
            configure(w,{n[2],n[3]});return;
        }
        if(op=="key" && args.size()==4 && n[2]>0 && n[2]<=255 && (n[3]==0 || n[3]==1)){
            if(n[3]){focus(w.id);activation.gesture();if(keys.insert(n[2]).second)key(n[2],true);}
            else if(keyboard==w.id && keys.erase(n[2]))key(n[2],false);
            return;
        }
        const bool move=op=="move" && args.size()==4;
        const bool button=op=="button" && args.size()==6 && n[2]>=272 && n[2]<=276 && (n[3]==0||n[3]==1);
        const bool scroll=op=="scroll" && args.size()==6 && n[2]>=-20 && n[2]<=20 && n[3]>=-20 && n[3]<=20;
        if((!move && !button && !scroll) || w.size.isEmpty())return;
        const int x=n[move?2:4],y=n[move?3:5];
        if(seat->drag() && seat->drag()->origin()){
            if(x>=0 && y>=0 && x<w.size.width() && y<w.size.height()){
                QPointF pt(x*double(w.destination.width())/w.size.width(),y*double(w.destination.height())/w.size.height());
                seat->drag()->dragMove(w.surface,pt);
                if(button && !n[3])seat->drag()->drop();
            }else if(button && !n[3])seat->drag()->cancelDrag();
            if(button && !n[3])releaseButtons();
            return;
        }
        if(!pointer.captured() && (x<0 || x>=w.size.width() || y<0 || y>=w.size.height())){
            // End an implicit button grab even if released outside the window.
            if(button && !n[3] && mouse==w.id && buttons.erase(n[2]))
                seat->sendMouseReleaseEvent(mapButton(n[2]));
            return;
        }
        if(pointer.captured() && mouse!=w.id)return;
        if(button && n[3] && !w.popup){
            bool dismissed=false;
            for(auto i=windows.rbegin();i!=windows.rend();++i){
                auto& v=i->second;
                if(v.popup && v.published){v.popup->sendPopupDone();dismissed=true;}
            }
            if(dismissed)return;
        }
        if(!pointer.captured()){
            if(mouse!=w.id){releaseButtons();mouse=w.id;}
            pointerPosition={x*double(w.destination.width())/w.size.width(),y*double(w.destination.height())/w.size.height()};
            seat->sendMouseMoveEvent(w.view,pointerPosition,pointerPosition);
            syncPointer();
        }
        if(button) {
            if(n[3]){if(!w.popup)focus(root(w.id));activation.gesture();if(buttons.insert(n[2]).second)seat->sendMousePressEvent(mapButton(n[2]));}
            else if(buttons.erase(n[2]))seat->sendMouseReleaseEvent(mapButton(n[2]));
        }
        if(scroll){
            if(n[2])seat->sendMouseWheelEvent(Qt::Horizontal,n[2]*120);
            if(n[3])seat->sendMouseWheelEvent(Qt::Vertical,n[3]*120);
        }
    }
    void readEvents(){
        if(fifo<0)return;
        for(int i=0;i<16;++i){
            char buf[4096];
            auto n=read(fifo,buf,sizeof(buf));if(n<=0)return;
            lines.append(buf,n);
            for(auto end=lines.indexOf('\n');end>=0;end=lines.indexOf('\n')){
                if(end>0 && end<256)route(lines.left(end));
                lines.remove(0,end+1);
            }
            if(lines.size()>255)lines.clear();
        }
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
       !fstatat(dir,"apfelkern-0",&st,AT_SYMLINK_NOFOLLOW) || errno!=ENOENT)return 66;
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
    const int w=std::clamp(qEnvironmentVariableIntValue("APFELKERN_WIDTH")?:840,64,4096);
    const int h=std::clamp(qEnvironmentVariableIntValue("APFELKERN_HEIGHT")?:430,32,4096);
    const int sw=std::clamp(qEnvironmentVariableIntValue("APFELKERN_SCREEN_WIDTH")?:1184,64,16384);
    const int sh=std::clamp(qEnvironmentVariableIntValue("APFELKERN_SCREEN_HEIGHT")?:720,32,16384);
    const int hz=std::clamp(qEnvironmentVariableIntValue("APFELKERN_HZ")?:72,10,240);
    int code;
    {
        Portal portal(bridge,in,{w,h},{sw,sh},hz);
        fprintf(stderr,"wayland ready apfelkern-0\n");
        code=app.exec();
    }
    close(in);close(bridge);return code;
}
