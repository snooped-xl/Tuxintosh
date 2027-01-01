// SPDX-License-Identifier: GPL-3.0-or-later
// Temporary playback-only PipeWire sink. Converts and mixes only streams
// explicitly sent here, then hands stereo frames to the Mac's Core Audio sink.
#define _GNU_SOURCE
#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <signal.h>
#include <math.h>
#include <unistd.h>
#include <limits.h>

struct sink {
    struct pw_stream *stream;
    struct pw_main_loop *mainloop;
    const char *name;
    struct pw_registry *registry;
    struct pw_metadata *defaults;
    struct spa_hook registry_hook,defaults_hook;
    struct spa_list links;
    bool ready,allowed,blocked;
    unsigned silent;
    int pipe;
};
// WirePlumber can remember a user's manual move and later link an unrelated
// client with the same application name. Accept only explicit targets of
// this private sink. Unexpected links cause a disconnect before forwarding
// the mix so the session manager can select another output.
struct route {
    struct sink *sink;
    struct spa_list link;
    struct spa_hook hook;
    struct pw_node *output;
    uint32_t id;
    bool accepted;
};
static const char *field(const struct spa_dict *d,const char *key){
    return d?spa_dict_lookup(d,key):NULL;
}
static void refresh(struct sink *s){
    struct route *r;
    s->allowed=false;
    spa_list_for_each(r,&s->links,link)if(!r->accepted)return;
    s->allowed=!spa_list_is_empty(&s->links);
}
static void unexpected(struct sink *s) {
    s->blocked=true;
    pw_main_loop_quit(s->mainloop);
}
static void source_info(void *data,const struct pw_node_info *info){
    struct route *r=data;
    if(!(info->change_mask&PW_NODE_CHANGE_MASK_PROPS))return;
    const char *target=field(info->props,PW_KEY_TARGET_OBJECT);
    if(!target)target=field(info->props,"node.target");
    const char *type=field(info->props,PW_KEY_MEDIA_CLASS);
    if(!type || strcmp(type,"Stream/Output/Audio") || !target || strcmp(target,r->sink->name)){
        unexpected(r->sink);
        return;
    }
    r->accepted=true;
    refresh(r->sink);
}
static const struct pw_node_events node_events={
    PW_VERSION_NODE_EVENTS,.info=source_info
};
static int metadata(void *data,uint32_t subject,const char *key,const char *type,const char *value){
    struct sink *s=data;
    if(subject==PW_ID_CORE && key && value && !strcmp(key,"default.audio.sink") && strstr(value,s->name))
        unexpected(s);
    return 0;
}
static const struct pw_metadata_events metadata_events={
    PW_VERSION_METADATA_EVENTS,.property=metadata
};
static void global(void *data,uint32_t id,uint32_t permissions,const char *type,
                   uint32_t version,const struct spa_dict *props) {
    struct sink *s=data;
    if(!strcmp(type,PW_TYPE_INTERFACE_Metadata) && !s->defaults){
        const char *key=field(props,PW_KEY_METADATA_NAME);
        if(!key || strcmp(key,"default"))return;
        s->defaults=pw_registry_bind(s->registry,id,type,SPA_MIN(version,(uint32_t)PW_VERSION_METADATA),0);
        if(s->defaults)pw_metadata_add_listener(s->defaults,&s->defaults_hook,&metadata_events,s);
        return;
    }
    if(strcmp(type,PW_TYPE_INTERFACE_Link))return;
    const char *in=field(props,"link.input.node"),*out=field(props,"link.output.node");
    if(!in || !out || strtoul(in,NULL,10)!=pw_stream_get_node_id(s->stream))return;
    s->allowed=false;
    struct route *r=calloc(1,sizeof(*r));
    if(!r){unexpected(s);return;}
    r->output=pw_registry_bind(s->registry,strtoul(out,NULL,10),PW_TYPE_INTERFACE_Node,PW_VERSION_NODE,0);
    if(!r->output){free(r);unexpected(s);return;}
    r->id=id;
    r->sink=s;
    spa_list_append(&s->links,&r->link);
    pw_node_add_listener(r->output,&r->hook,&node_events,r);
}
static void remove_route(struct route *r){
    spa_hook_remove(&r->hook);
    spa_list_remove(&r->link);
    pw_proxy_destroy((struct pw_proxy *)r->output);
    free(r);
}
static void removed(void *data,uint32_t id){
    struct sink *s=data;
    struct route *r;
    spa_list_for_each(r,&s->links,link)if(r->id==id){
        remove_route(r);
        refresh(s);
        return;
    }
}
static const struct pw_registry_events registry_events={
    PW_VERSION_REGISTRY_EVENTS,.global=global,.global_remove=removed
};
static void stream_state(void *userdata, enum pw_stream_state old,
                     enum pw_stream_state state,const char *message) {
    struct sink *s=userdata;
    if(state==PW_STREAM_STATE_ERROR ||
       (state==PW_STREAM_STATE_UNCONNECTED && old!=PW_STREAM_STATE_UNCONNECTED)){
        pw_main_loop_quit(s->mainloop);
    }else if(state==PW_STREAM_STATE_PAUSED && !s->ready){
        s->ready=true;
        if(write(STDOUT_FILENO,"1",1)!=1)pw_main_loop_quit(s->mainloop);
    }
}
static void push(struct sink *s,float *samples,uint32_t count) {
    while(count>0){
        // Atomic nonblocking writes only. Never back up PipeWire when the
        // guest pauses. Drop a whole block if the FIFO is full.
        uint32_t n=SPA_MIN(count,(uint32_t)(PIPE_BUF/sizeof(float)));
        bool signal=false;
        for(unsigned i=0;i<n;i++)if(samples[i]!=0.f){signal=true;break;}
        if(signal)s->silent=0;
        else if(s->silent<2*48000*2)s->silent+=n;
        if(s->silent<2*48000*2) {
            ssize_t rc=write(s->pipe,samples,n*sizeof(float));
            if(rc<0 && errno==EPIPE){pw_main_loop_quit(s->mainloop);return;}
        }
        samples+=n;count-=n;
    }
}
static void process(void *userdata) {
    struct sink *s=userdata;
    struct pw_buffer *b=pw_stream_dequeue_buffer(s->stream);
    if(!b)return;
    struct spa_buffer *buf=b->buffer;
    if(s->allowed && !s->blocked && buf && buf->n_datas==1){
        struct spa_data *d=&buf->datas[0];
        if(d->data && d->chunk && d->maxsize){
            uint32_t offset=d->chunk->offset%d->maxsize;
            uint32_t bytes=SPA_MIN(d->chunk->size,d->maxsize-offset);
            if((offset&3)==0)push(s,(float *)((unsigned char *)d->data+offset),bytes/8*2);
        }
    }
    pw_stream_queue_buffer(s->stream,b);
}
static const struct pw_stream_events events={
    PW_VERSION_STREAM_EVENTS,.state_changed=stream_state,.process=process
};
static void done(void *data,int fd,uint32_t events) {
    pw_main_loop_quit(((struct sink *)data)->mainloop);
}
int main(int argc,char **argv) {
    if(argc!=3)return 64;
    const char *name=argv[1];
    if(strncmp(name,"tux.playback.",13)!=0||strlen(name)!=45||strspn(name+13,"0123456789abcdef")!=32)return 64;
    struct sink s={.name=name,.pipe=atoi(argv[2]),.silent=2*48000*2};
    struct stat st;
    int flags=fcntl(s.pipe,F_GETFL);
    if(s.pipe<=2 || flags<0 || !(flags&O_NONBLOCK) || (flags&O_ACCMODE)!=O_WRONLY ||
            fstat(s.pipe,&st) || !S_ISFIFO(st.st_mode) || st.st_uid!=geteuid() ||
            st.st_nlink!=1 || (st.st_mode&077))return 65;
    signal(SIGPIPE,SIG_IGN);
    pw_init(&argc,&argv);
    s.mainloop=pw_main_loop_new(NULL);
    if(!s.mainloop)return 1;
    struct pw_loop *loop=pw_main_loop_get_loop(s.mainloop);
    struct pw_properties *props=pw_properties_new(
        PW_KEY_NODE_NAME,name,
        PW_KEY_NODE_DESCRIPTION,"Tuxintosh Mac playback",
        PW_KEY_MEDIA_NAME,"Linux app output",
        PW_KEY_MEDIA_TYPE,"Audio",
        PW_KEY_MEDIA_CLASS,"Audio/Sink",
        PW_KEY_MEDIA_CATEGORY,"Playback",
        PW_KEY_NODE_VIRTUAL,"true",
        PW_KEY_PRIORITY_SESSION,"-100000",
        PW_KEY_PRIORITY_DRIVER,"0",
        PW_KEY_NODE_LATENCY,"1024/48000",
        PW_KEY_NODE_AUTOCONNECT,"false",
        PW_KEY_AUDIO_CHANNELS,"2",
        "audio.position","[ FL FR ]",
        "node.link-group",name,
        "node.dont-reconnect","true",
        "node.always-process","false",
        "node.pause-on-idle","true",NULL);
    s.stream=pw_stream_new_simple(loop,name,props,&events,&s);
    // A window can exit while its app is silent. No write means no EPIPE.
    // Watch for reader loss without waking on a continuously writable pipe.
    if(!s.stream || !pw_loop_add_io(loop,0,SPA_IO_IN|SPA_IO_ERR|SPA_IO_HUP,false,done,&s) ||
            !pw_loop_add_io(loop,s.pipe,SPA_IO_ERR|SPA_IO_HUP,false,done,&s))return 1;
    uint8_t scratch[1024];
    struct spa_pod_builder b=SPA_POD_BUILDER_INIT(scratch,sizeof scratch);
    struct spa_audio_info_raw raw={
        .format=SPA_AUDIO_FORMAT_F32_LE,.rate=48000,.channels=2,
        .position={SPA_AUDIO_CHANNEL_FL,SPA_AUDIO_CHANNEL_FR}
    };
    const struct spa_pod *format=spa_format_audio_raw_build(&b,SPA_PARAM_EnumFormat,&raw);
    if(!format||pw_stream_connect(s.stream,PW_DIRECTION_INPUT,PW_ID_ANY,
                    PW_STREAM_FLAG_MAP_BUFFERS|PW_STREAM_FLAG_RT_PROCESS,&format,1)<0)return 1;
    spa_list_init(&s.links);
    s.registry=pw_core_get_registry(pw_stream_get_core(s.stream),PW_VERSION_REGISTRY,0);
    if(!s.registry)return 1;
    pw_registry_add_listener(s.registry,&s.registry_hook,&registry_events,&s);
    pw_main_loop_run(s.mainloop);
    while(!spa_list_is_empty(&s.links))remove_route(spa_list_first(&s.links,struct route,link));
    if(s.defaults){
        spa_hook_remove(&s.defaults_hook);
        pw_proxy_destroy((struct pw_proxy *)s.defaults);
    }
    spa_hook_remove(&s.registry_hook);
    pw_proxy_destroy((struct pw_proxy *)s.registry);
    pw_stream_destroy(s.stream);
    pw_main_loop_destroy(s.mainloop);
    pw_deinit();
    return 0;
}
