// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QMimeData>

// A single explicit key gesture, one focused client and one UTF-8 payload.
// Never poll the host clipboard or retain arbitrary client MIME offerings.
// Both named pipes carry only atomic records. No regular file fallback.
class SelectionBridge final:public QObject {
    struct Packet {
        uint32_t surface,token,length;
        char text[4084];
    };
    static_assert(sizeof(Packet)==4096);
    int dir=-1,in=-1,copyRead=-1;
    bool ownsIn=false,ownsOut=false;
    QPointer<QWaylandSurface> focus;
    QTimer deadline;
    QSocketNotifier* notifier=nullptr;
    wl_protocol_logger* gesture=nullptr;
    std::map<uint32_t,QByteArray> offered;
    QByteArray bytes;
    uint32_t target=0,token=0;
    static bool plain(const QByteArray& data){
        return !data.isEmpty() && data.size()<=qsizetype(sizeof(Packet::text)) && !data.contains('\0') &&
               QString::fromUtf8(data).toUtf8()==data;
    }
    static void selectionRequest(void* ptr,wl_protocol_logger_type direction,const wl_protocol_logger_message* msg){
        if(direction!=WL_PROTOCOL_LOGGER_REQUEST)return;
        auto* self=static_cast<SelectionBridge*>(ptr);
        if(!self->focus || self->copyRead>=0 ||
           wl_resource_get_client(msg->resource)!=self->focus->waylandClient())return;
        auto* type=wl_resource_get_class(msg->resource);
        if(!strcmp(type,"wl_data_source") && !strcmp(msg->message->name,"offer") && msg->arguments_count==1){
            const auto mime=QByteArray(msg->arguments[0].s);
            if(self->offered.size()<16 && (mime=="text/plain" || mime.toLower()=="text/plain;charset=utf-8"))
                self->offered[wl_resource_get_id(msg->resource)]=mime;
            return;
        }
        if(strcmp(type,"wl_data_device") || strcmp(msg->message->name,"set_selection") || msg->arguments_count!=2)return;
        auto* source=reinterpret_cast<wl_resource*>(msg->arguments[0].o);
        if(!source || wl_resource_get_client(source)!=self->focus->waylandClient())return;
        auto it=self->offered.find(wl_resource_get_id(source));
        if(it==self->offered.end())return;
        int fds[2];if(pipe2(fds,O_CLOEXEC|O_NONBLOCK))return;
        self->copyRead=fds[0];
        self->notifier=new QSocketNotifier(self->copyRead,QSocketNotifier::Read,self);
        connect(self->notifier,&QSocketNotifier::activated,self,[self]{self->finishCopy();});
        wl_data_source_send_send(source,it->second.constData(),fds[1]);
        close(fds[1]);
    }
    void finishCopy(){
        char buf[4096];
        while(true){
            auto n=read(copyRead,buf,sizeof buf);
            if(n<0 && errno==EINTR)continue;
            if(n<0 && errno==EAGAIN)return;
            if(n<=0){
                if(!n && plain(bytes) && focus){
                    Packet p{};p.surface=target;p.token=token;p.length=bytes.size();
                    memcpy(p.text,bytes.constData(),p.length);
                    int out=openat(dir,"clip-out",O_CLOEXEC|O_NOFOLLOW|O_WRONLY|O_NONBLOCK);
                    if(out>=0){
                        struct stat st{};
                        if(!fstat(out,&st) && S_ISFIFO(st.st_mode) && st.st_uid==getuid())
                            {auto sent=write(out,&p,sizeof p);(void)sent;}
                        close(out);
                    }
                }
                cancel();return;
            }
            bytes.append(buf,n);
            if(bytes.size()>qsizetype(sizeof(Packet::text))){cancel();return;}
        }
    }
public:
    void setup(int input){
        dir=input;
        ownsIn=!mkfifoat(dir,"clip-in",0600);
        ownsOut=!mkfifoat(dir,"clip-out",0600);
        if(ownsIn)in=openat(dir,"clip-in",O_CLOEXEC|O_NOFOLLOW|O_RDWR|O_NONBLOCK);
        // The entire input directory is private (0700) and guest-owned.
        // Linux does not permit user.idroid.owner xattrs on FIFOs.
        if(in>=0 && fchmod(in,0622))qFatal("cannot configure clipboard pipe");
        if(ownsOut){
            int out=openat(dir,"clip-out",O_CLOEXEC|O_NOFOLLOW|O_RDWR|O_NONBLOCK);
            if(out<0 || fchmod(out,0644))qFatal("cannot configure clipboard reply pipe");
            close(out);
        }
        deadline.setSingleShot(true);
        connect(&deadline,&QTimer::timeout,this,[this]{cancel();});
    }
    void cancel(){
        if(gesture){wl_protocol_logger_destroy(gesture);gesture=nullptr;}
        if(notifier){notifier->setEnabled(false);notifier->deleteLater();notifier=nullptr;}
        if(copyRead>=0){close(copyRead);copyRead=-1;}
        offered.clear();bytes.clear();focus=nullptr;deadline.stop();
    }
    void arm(QWaylandSurface* surface,uint32_t id,uint32_t nonce){
        cancel();if(!ownsOut || !surface || !nonce)return;
        target=id;token=nonce;focus=surface;deadline.start(1200);
        gesture=wl_display_add_protocol_logger(surface->compositor()->display(),selectionRequest,this);
    }
    bool paste(QWaylandSurface* surface,uint32_t id,uint32_t nonce){
        if(in<0 || !surface || !nonce)return false;
        Packet p{};
        for(int budget=0;budget<16;++budget){
            if(read(in,&p,sizeof p)!=sizeof p)return false;
            if(p.surface!=id || p.token!=nonce || p.length>sizeof p.text)continue;
            QByteArray text(p.text,p.length);if(!plain(text))return false;
            QMimeData data;
            data.setData("text/plain",text);
            data.setData("text/plain;charset=utf-8",text);
            surface->compositor()->overrideSelection(&data);
            surface->updateSelection();
            return true;
        }
        return false;
    }
    ~SelectionBridge()override{
        cancel();
        if(in>=0)close(in);
        if(ownsIn)unlinkat(dir,"clip-in",0);
        if(ownsOut)unlinkat(dir,"clip-out",0);
    }
};
