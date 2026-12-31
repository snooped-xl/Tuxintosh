// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../ClipboardPaths.h"
#include "../ClipboardWire.h"
#include <QSocketNotifier>
#include <QStringConverter>
#include <functional>
#include <vector>

// Per-gesture and focused-selection transport. Never install Mac clipboard data
// in Qt's compositor-wide retained selection, where another client could request it.
class SelectionBridge final:public QObject {
    static_assert(sizeof(ClipPacket)==4096);
    int dir=-1,in=-1,copyRead=-1,copyOut=-1;
    bool ownsIn=false,ownsOut=false;
    QPointer<QWaylandSurface> focus, activeSurface;
    uint32_t activeId=0;
    QTimer deadline,arrival;
    QSocketNotifier *reader=nullptr,*writer=nullptr;
    QByteArray bytes;
    uint32_t target=0,token=0,format=0,sent=0;
    uint64_t generation=0;
    bool menuOpen=false,requested=false,armed=false,copyGrace=false;
    std::vector<int> waiting;
    std::function<void(wl_client*)> cancelClientSelection;

    // A menu advertises a type, never clipboard bytes. A zero-length
    // reverse record asks the still-focused Mac window for that type.
    bool requestMenuData(){
        int fd=openat(dir,"clip-out",O_CLOEXEC|O_NOFOLLOW|O_WRONLY|O_NONBLOCK);
        if(fd<0)return false;
        struct stat st{};
        ClipPacket packet{};
        packet.surface=target;packet.token=token;
        const bool ok=!fstat(fd,&st) && S_ISFIFO(st.st_mode) && st.st_uid==getuid() &&
                      write(fd,&packet,sizeof packet)==sizeof packet;
        close(fd);
        return ok;
    }

    struct Incoming {
        uint32_t id=0,token=0,kind=0,total=0;
        QByteArray data;
    } incoming;
    struct Offer {QPointer<SelectionBridge> bridge;uint64_t generation;};
    struct Stream {QSocketNotifier *notifier;qsizetype offset;};
    std::map<int,Stream> streams;

    static QByteArray normalizeMime(const QByteArray &raw){
        QByteArray out;
        out.reserve(raw.size());
        for(char ch:raw){
            if(ch==' ' || ch=='\t' || ch=='\r' || ch=='\n')continue;
            if(ch>='A' && ch<='Z')ch=char(ch-'A'+'a');
            out.append(ch);
        }
        return out;
    }
    static uint32_t kind(const QByteArray &raw){
        const QByteArray mime=normalizeMime(raw);
        if(mime=="text/uri-list")return ClipFiles;
        if(mime=="image/png")return ClipPNG;
        if(mime=="utf8_string" || mime=="text/plain" || mime=="text/plain;charset=utf-8" ||
           mime=="string" || mime=="text")return ClipText;
        return 0;
    }
    static int mimeRank(const QByteArray &raw){
        const uint32_t k=kind(raw);
        if(!k)return 0;
        const QByteArray mime=normalizeMime(raw);
        if(k==ClipFiles)return 30;
        if(k==ClipPNG)return 20;
        if(mime=="text/plain;charset=utf-8")return 13;
        if(mime=="utf8_string")return 12;
        if(mime=="text/plain")return 11;
        return 10;
    }
    static bool valid(uint32_t type,const QByteArray &data){
        if(data.isEmpty() || data.size()>clipLimit(type))return false;
        if(type==ClipPNG)return clipPNG(data.constData(),uint32_t(data.size()));
        return !data.contains('\0') && data.isValidUtf8();
    }
    static void retire(QSocketNotifier *&n,int &fd){
        if(n){n->setEnabled(false);n->deleteLater();n=nullptr;}
        if(fd>=0){close(fd);fd=-1;}
    }

    void cancelCopy(){
        retire(reader,copyRead);
        retire(writer,copyOut);
        deadline.stop();
        armed=false;copyGrace=false;
        target=0;token=0;format=0;sent=0;
        if(streams.empty() && waiting.empty() && !menuOpen)bytes.clear();
    }

    void readCopy(){
        if(!focus && !copyGrace){cancelCopy();return;}
        char buf[16384];
        for(int i=0;i<32;++i){
            auto n=read(copyRead,buf,sizeof buf);
            if(n<0 && errno==EINTR)continue;
            if(n<0 && errno==EAGAIN)return;
            if(n<0 || (n>0 && bytes.size()+n>clipLimit(format))){cancelCopy();return;}
            if(n){bytes.append(buf,n);continue;}
            retire(reader,copyRead);
            if(format==ClipFiles)bytes=hostToMacUrls(bytes);
            if(!valid(format,bytes)){cancelCopy();return;}
            copyOut=openat(dir,"clip-out",O_CLOEXEC|O_NOFOLLOW|O_WRONLY|O_NONBLOCK);
            struct stat st{};
            if(copyOut<0 || fstat(copyOut,&st) || !S_ISFIFO(st.st_mode) || st.st_uid!=getuid()){cancelCopy();return;}
            writer=new QSocketNotifier(copyOut,QSocketNotifier::Write,this);
            connect(writer,&QSocketNotifier::activated,this,[this]{sendCopy();});
            sendCopy();return;
        }
    }
    void sendCopy(){
        if(!focus && !copyGrace){cancelCopy();return;}
        for(int i=0;i<64;++i){
            ClipPacket p;
            auto count=clipEncode(&p,target,token,format,bytes.constData(),uint32_t(bytes.size()),sent);
            if(!count){cancelCopy();return;}
            auto n=write(copyOut,&p,sizeof p);
            if(n<0 && errno==EINTR)continue;
            if(n<0 && errno==EAGAIN)return;
            if(n!=sizeof p || (sent+=count)==bytes.size()){cancelCopy();return;}
        }
    }
    void drain(){
        for(int i=0;i<128;++i){
            ClipPacket p;auto n=read(in,&p,sizeof p);
            if(n<0 && errno==EINTR)continue;
            if(n!=sizeof p)return;
            ClipFragment chunk;
            if(!clipDecode(&p,&chunk)){incoming={};continue;}
            if(!chunk.offset){
                incoming={p.surface,p.token,chunk.kind,chunk.total,{}};
                arrival.start(30000);
            }
            if(incoming.id!=p.surface || incoming.token!=p.token || incoming.kind!=chunk.kind ||
               incoming.total!=chunk.total || incoming.data.size()!=chunk.offset){incoming={};continue;}
            incoming.data.append(chunk.data,chunk.count);
        }
    }
    void writeOffer(int fd){
        auto it=streams.find(fd);if(it==streams.end())return;
        auto &o=it->second;
        if(focus && o.offset<bytes.size()){
            auto n=write(fd,bytes.constData()+o.offset,std::min<qsizetype>(bytes.size()-o.offset,262144));
            if(n<0 && (errno==EINTR || errno==EAGAIN))return;
            if(n>0 && (o.offset+=n)<bytes.size())return;
        }
        retire(o.notifier,fd);streams.erase(it);
    }
    static void receive(wl_client *client,wl_resource *r,const char *mime,int fd){
        auto *offer=static_cast<Offer*>(wl_resource_get_user_data(r));
        auto *self=offer->bridge.data();
        struct stat st{};
        if(!self || self->generation!=offer->generation || !self->focus ||
           self->focus->waylandClient()!=client || self->format!=kind(mime) || self->streams.size()+self->waiting.size()>=4 ||
           fstat(fd,&st) || (!S_ISFIFO(st.st_mode) && !S_ISSOCK(st.st_mode)) ||
           fcntl(fd,F_SETFL,O_NONBLOCK)<0){
            close(fd);return;
        }
        if(self->menuOpen && self->bytes.isEmpty()){
            self->waiting.push_back(fd);
            if(!self->requested){
                self->requested=true;
                if(!self->requestMenuData())self->cancel();
            }
            return;
        }
        self->startStream(fd);
    }
    void startStream(int fd){
        auto *w=new QSocketNotifier(fd,QSocketNotifier::Write,this);
        streams.emplace(fd,Stream{w,0});
        connect(w,&QSocketNotifier::activated,this,[this,fd]{writeOffer(fd);});
        writeOffer(fd);
    }
    void revokeOffer(){
        ++generation;
        menuOpen=requested=false;
        for(int fd:waiting)close(fd);
        waiting.clear();
        for(auto& [key,o]:streams){int fd=key;retire(o.notifier,fd);}
        streams.clear();
        if(copyRead<0 && copyOut<0)bytes.clear();
    }
    bool offerToFocus(){
        static const struct wl_data_offer_interface impl{
            [](wl_client*,wl_resource*,uint32_t,const char*){},receive,
            [](wl_client*,wl_resource *r){wl_resource_destroy(r);},
            [](wl_client*,wl_resource*){},[](wl_client*,wl_resource*,uint32_t,uint32_t){}
        };
        std::vector<wl_resource*> devices;
        auto* client=focus->waylandClient();
        wl_client_for_each_resource(client,[](wl_resource *r,void *p){
            auto& v=*static_cast<std::vector<wl_resource*>*>(p);
            if(v.size()<8 && !strcmp(wl_resource_get_class(r),"wl_data_device"))v.push_back(r);
            return WL_ITERATOR_CONTINUE;
        },&devices);
        if(!devices.empty() && cancelClientSelection)cancelClientSelection(client);
        for(auto *dev:devices){
            auto *r=wl_resource_create(client,&wl_data_offer_interface,wl_resource_get_version(dev),0);
            if(!r){wl_client_post_no_memory(client);return false;}
            wl_resource_set_implementation(r,&impl,new Offer{this,generation},[](wl_resource *res){
                delete static_cast<Offer*>(wl_resource_get_user_data(res));
            });
            wl_data_device_send_data_offer(dev,r);
            if(format==ClipText){
                wl_data_offer_send_offer(r,"text/plain;charset=utf-8");
                wl_data_offer_send_offer(r,"UTF8_STRING");
            }
            wl_data_offer_send_offer(r,format==ClipPNG?"image/png":format==ClipFiles?"text/uri-list":"text/plain");
            wl_data_device_send_selection(dev,r);
        }
        return !devices.empty();
    }

public:
    void setFocused(QWaylandSurface *surface,uint32_t id){
        if(activeSurface==surface && activeId==id)return;
        activeSurface=surface;
        activeId=surface?id:0;
        // Always revoke paste offers immediately on focus loss so an unfocused
        // client can never read Mac clipboard data. Keep an already-in-flight
        // copy alive briefly so fast Cmd+C followed by Cmd+Tab completes.
        revokeOffer();
        if(copyRead>=0 || copyOut>=0){
            focus=nullptr;
            armed=false;
            copyGrace=true;
            deadline.start(1500);
        }else{
            cancelCopy();
            focus=nullptr;
        }
    }

    void onSelection(wl_client *client,wl_resource *source,const std::vector<QByteArray> &mimes){
        if(!source || !client)return;
        // Allow either an explicitly armed gesture (Cmd+C / Ctrl+C / menu) or
        // a spontaneous selection from the currently focused client (e.g.
        // toolbar "Copy Password" / "Copy Link" buttons or Ctrl+B).
        const bool isArmed=armed && focus && focus->waylandClient()==client;
        const bool isSpontaneous=!isArmed && activeSurface && activeId &&
                                 activeSurface->waylandClient()==client;
        if(!isArmed && !isSpontaneous)return;

        QByteArray bestMime;
        int bestScore=0;
        for(const auto &m:mimes){
            const int score=mimeRank(m);
            if(score>bestScore){bestScore=score;bestMime=m;}
        }
        if(!bestScore)return;

        // If a previous spontaneous copy is still draining, replace it cleanly;
        // do not interrupt an explicit in-flight gesture transfer.
        if(copyRead>=0 || copyOut>=0){
            if(token!=ClipSpontaneousToken)return;
            cancelCopy();
        }
        int fds[2];
        if(pipe2(fds,O_CLOEXEC))return;
        if(fcntl(fds[0],F_SETFL,O_NONBLOCK)<0){close(fds[0]);close(fds[1]);return;}
        if(menuOpen)revokeOffer();
        if(!isArmed){
            focus=activeSurface;
            target=activeId;
            token=ClipSpontaneousToken;
        }
        copyGrace=false;
        bytes.clear();
        sent=0;
        format=kind(bestMime);
        copyRead=fds[0];
        deadline.start(30000);
        reader=new QSocketNotifier(fds[0],QSocketNotifier::Read,this);
        connect(reader,&QSocketNotifier::activated,this,[this]{readCopy();});
        wl_data_source_send_send(source,bestMime.constData(),fds[1]);
        close(fds[1]);
    }

    void setup(int inputDir,std::function<void(wl_client*)> cancelSel){
        dir=inputDir;
        cancelClientSelection=std::move(cancelSel);
        auto make=[&](const char *name,mode_t mode,bool &owned){
            if(!mkfifoat(dir,name,0600))owned=true;
            else if(errno!=EEXIST)return false;
            struct stat st{};
            if(fstatat(dir,name,&st,AT_SYMLINK_NOFOLLOW) || !S_ISFIFO(st.st_mode) || st.st_nlink!=1 || st.st_uid!=getuid())return false;
            return !fchmodat(dir,name,mode,0);
        };
        if(!make("clip-in",0622,ownsIn) || !make("clip-out",0644,ownsOut))return;
        in=openat(dir,"clip-in",O_CLOEXEC|O_NOFOLLOW|O_RDWR|O_NONBLOCK);
        if(in<0)return;
        auto *n=new QSocketNotifier(in,QSocketNotifier::Read,this);
        connect(n,&QSocketNotifier::activated,this,[this]{drain();});
        deadline.setSingleShot(true);connect(&deadline,&QTimer::timeout,this,[this]{cancel();});
        arrival.setSingleShot(true);connect(&arrival,&QTimer::timeout,this,[this]{incoming={};});
    }
    void cancel(){
        revokeOffer();
        cancelCopy();
        focus=nullptr;
        arrival.stop();incoming={};
    }
    void arm(QWaylandSurface *surface,uint32_t id,uint32_t seq){
        cancel();
        if(in<0 || !surface || !surface->waylandClient() || !seq)return;
        focus=surface;target=id;token=seq;armed=true;
        deadline.start(8000);
    }
    void menu(QWaylandSurface *surface,uint32_t id,uint32_t seq,uint32_t type){
        if(type && !clipLimit(type))return;
        arm(surface,id,seq);
        if(!focus)return;
        deadline.start(10000);
        menuOpen=true;requested=false;
        format=type;
        if(format && !offerToFocus())cancel();
    }
    void revoke(uint32_t id,uint32_t seq){
        if(menuOpen && target==id && token==seq)cancel();
    }
    void deliver(uint32_t id,uint32_t seq){
        if(!menuOpen || !requested || !focus || target!=id || token!=seq || waiting.empty())return;
        drain();
        if(incoming.id!=id || incoming.token!=seq || incoming.kind!=format ||
           incoming.data.size()!=qsizetype(incoming.total)){cancel();return;}
        bytes=std::move(incoming.data);incoming={};arrival.stop();
        if(format==ClipFiles)bytes=macToHostUrls(bytes);
        if(!valid(format,bytes)){cancel();return;}
        menuOpen=requested=false;deadline.start(30000);
        auto pending=std::move(waiting);waiting.clear();
        for(int fd:pending)startStream(fd);
    }
    bool paste(QWaylandSurface *surface,uint32_t id,uint32_t seq){
        if(in<0 || !surface || !surface->waylandClient() || !seq)return false;
        drain();
        if(incoming.id!=id || incoming.token!=seq || incoming.data.size()!=qsizetype(incoming.total))return false;
        auto p=std::move(incoming);cancel();
        if(p.kind==ClipFiles)p.data=macToHostUrls(p.data);
        if(!valid(p.kind,p.data))return false;
        focus=surface;target=id;token=seq;format=p.kind;bytes=std::move(p.data);
        deadline.start(30000);
        if(offerToFocus())return true;
        cancel();return false;
    }
    ~SelectionBridge()override{
        cancel();
        if(in>=0)close(in);
        if(ownsIn)unlinkat(dir,"clip-in",0);
        if(ownsOut)unlinkat(dir,"clip-out",0);
    }
};
