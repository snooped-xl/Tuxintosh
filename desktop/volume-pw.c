// SPDX-License-Identifier: GPL-3.0-or-later
// The PipeWire half of Tuxintosh Sound. Only playback stream proxies, never
// a sink, source, monitor, or loopback. WirePlumber saves volume, mute and
// channelVolumes across logins. Only apply temporary software multipliers.
#include <pipewire/pipewire.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#define MAX_APPS 512
#define MAX_TOKEN 96
#define SINK_LEN 45
struct identity {
    char token[MAX_TOKEN+1];
    int pid;
    unsigned long long birth;
    char sink[SINK_LEN+1];
};
struct stream {
    struct spa_list link;
    struct pw_node *node;
    struct spa_hook hook;
    uint32_t id, client;
    int pid;
    char token[MAX_TOKEN+1];
    bool allowed, selected, requested, ready, touched;
    uint32_t channels;
    float base[64], app[64];
    bool mute, soft_mute;
    float last;
};
struct client {
    struct spa_list link;
    struct pw_client *proxy;
    struct spa_hook hook;
    uint32_t id;
    int peer_pid, app_pid;
    char token[MAX_TOKEN+1];
};
// The manager approves exact names, while PipeWire reports actual links.
// Keep these lifetimes separate: links may arrive before the app is
// registered, and a stream can move to another app's active Mac output.
struct sink {
    struct spa_list link;
    uint32_t id;
    char name[SINK_LEN+1];
};
struct route {
    struct spa_list link;
    uint32_t id, source, destination;
};
static const char *shared_sink;
static struct spa_list streams, clients, routes, sinks;
static struct identity apps[MAX_APPS];
static size_t napps;
static int route_seq = -1;
static bool valid_sink(const char *name) {
    return name && !strncmp(name,"tux.playback.",13) &&
           strlen(name)==SINK_LEN && strspn(name+13,"0123456789abcdef")==32;
}
static bool approved(uint32_t id) {
    struct sink *sink;
    spa_list_for_each(sink,&sinks,link) if(sink->id==id) {
        if(shared_sink && !strcmp(sink->name,shared_sink))return true;
        for(size_t i=0;i<napps;i++)
            if(!strcmp(sink->name,apps[i].sink))return true;
        break;
    }
    return false;
}
static bool via_mac(uint32_t id) {
    struct route *r;
    spa_list_for_each(r,&routes,link)
        if(r->source==id && approved(r->destination))return true;
    return false;
}
static float gain=1.f;
static struct pw_main_loop *mainloop;
static struct pw_loop *loop;
static struct pw_core *core;
static struct pw_registry *registry;
static struct spa_source *command_source, *timer;
static bool exiting=false;
static int done_seq;

static const char *prop(const struct spa_dict *d, const char *key) {
    const char *v=d?spa_dict_lookup(d,key):NULL;
    return v?v:"";
}
static int number(const char *s) {
    char *end;
    long v=strtol(s,&end,10);
    return *s && !*end && v>0 && v<=INT_MAX ? (int)v : 0;
}
static void copy_token(char *dest,const struct spa_dict *dict) {
    const char *t=prop(dict,"tuxintosh.session");
    size_t n=strnlen(t,MAX_TOKEN+1);
    if(n && n<=MAX_TOKEN) memcpy(dest,t,n+1);
    else dest[0]=0;
}
static bool registered(const char *token) {
    if(!*token)return false;
    for(size_t i=0;i<napps;i++) if(!strcmp(token,apps[i].token)) return true;
    return false;
}
// Only numeric parent and start time. Never read environment, cmdline or
// client profiles. Require the recorded start time to protect against PID reuse.
static bool descendant(int pid) {
    if(!napps)return false;
    for(int depth=0;pid>1 && depth<32;depth++) {
        char path[64],buf[4096];
        snprintf(path,sizeof path,"/proc/%d/stat",pid);
        int fd=open(path,O_RDONLY|O_CLOEXEC);
        if(fd<0)break;
        ssize_t n=read(fd,buf,sizeof buf-1);
        close(fd);
        if(n<=0)break;
        buf[n]=0;
        char *p=strrchr(buf,')');
        if(!p || p+4>=buf+n)break;
        p+=4;
        int parent=0;
        for(int field=4;field<=22;field++) {
            char *end;
            unsigned long long v=strtoull(p,&end,10);
            if(end==p)return false;
            if(field==4)parent=v<=INT_MAX?(int)v:0;
            if(field==22)for(size_t i=0;i<napps;i++)
                if(pid==apps[i].pid && v && v==apps[i].birth)return true;
            p=end;
        }
        pid=parent;
    }
    return false;
}
static bool mine(const struct stream *s) {
    if(!s->allowed||exiting||napps==0)return false;
    if(s->token[0])return registered(s->token);
    struct client *c;
    spa_list_for_each(c,&clients,link) if(c->id==s->client) {
        if(c->token[0])return registered(c->token);
        if(descendant(c->peer_pid)||descendant(c->app_pid))return true;
        break;
    }
    return descendant(s->pid);
}
// A proxy represents exactly one generation. No command to a global node
// number that may have been reused for a different app after enumeration.
static void write_gain(struct stream *s,float factor,bool force) {
    if(!s->ready || (!force && s->last==factor))return;
    if(factor==1.f && !s->touched)return;
    float out[64];
    for(uint32_t i=0;i<s->channels;i++)out[i]=s->base[i]*factor;
    uint8_t buf[1024];
    struct spa_pod_builder b=SPA_POD_BUILDER_INIT(buf,sizeof(buf));
    // Audio adapters use either software or user mixer controls depending
    // on which were written last. Carry forward channel balance and mute.
    const struct spa_pod *pod=spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_Props,SPA_PARAM_Props,
        SPA_PROP_softVolumes,SPA_POD_Array(sizeof(float),SPA_TYPE_Float,s->channels,out),
        SPA_PROP_softMute,SPA_POD_Bool(s->mute || s->soft_mute));
    if(pod && pw_node_set_param(s->node,SPA_PARAM_Props,0,pod)>=0){
        s->last=factor;
        s->touched=factor!=1.f;
    }
}
static void refresh(struct stream *s) {
    bool want=mine(s) && !via_mac(s->id);
    // Wait a single graph round trip before enabling host gain during
    // unlink/relink. Release gain immediately on a new Mac link.
    if(want && !s->selected && route_seq>=0)return;
    if(want&&!s->selected){
        s->selected=true;
        if(!s->requested){
            s->requested=true;
            uint32_t prop=SPA_PARAM_Props;
            pw_node_subscribe_params(s->node,&prop,1);
        }
    }
    if(!want) {
        if(s->touched)write_gain(s,1.f,false);
        s->selected=false;
        return;
    }
    if(s->ready)write_gain(s,gain,false);
}
static void rematch(void) {
    struct stream *s;
    spa_list_for_each(s,&streams,link)refresh(s);
}
static void node_param(void *data,int seq,uint32_t id,uint32_t index,
                       uint32_t next,const struct spa_pod *param){
    struct stream *s=data;
    if(!param || id!=SPA_PARAM_Props || !s->requested || exiting)return;
    const struct spa_pod_prop *p=spa_pod_find_prop(param,NULL,SPA_PROP_channelVolumes);
    float values[64];
    if(!p || !spa_pod_is_array(&p->value) ||
       SPA_POD_ARRAY_N_VALUES(&p->value)>64)return;
    uint32_t n=spa_pod_copy_array(&p->value,SPA_TYPE_Float,values,64);
    if(!n)return;
    for(uint32_t i=0;i<n;i++)if(!isfinite(values[i])||values[i]<0||values[i]>64)return;
    bool mute=false;
    p=spa_pod_find_prop(param,NULL,SPA_PROP_mute);
    if(!p || spa_pod_get_bool(&p->value,&mute)<0)return;
    // Our writes change only softVolumes/softMute. Treat only changes in
    // the user mixer as a new base; never multiply an echo of our own gain.
    bool fresh=!s->ready;
    size_t bytes=n*sizeof(float);
    bool changed=fresh || n!=s->channels || memcmp(s->app,values,bytes);
    if(!changed && mute==s->mute)return;
    if(changed){
        memcpy(s->app,values,bytes);
        memcpy(s->base,values,bytes);
        s->channels=n;
    }
    if(fresh){
        p=spa_pod_find_prop(param,NULL,SPA_PROP_softMute);
        if(p)spa_pod_get_bool(&p->value,&s->soft_mute);
        p=spa_pod_find_prop(param,NULL,SPA_PROP_softVolumes);
        if(p && spa_pod_is_array(&p->value) && SPA_POD_ARRAY_N_VALUES(&p->value)==n &&
           spa_pod_copy_array(&p->value,SPA_TYPE_Float,values,64)==n){
            for(uint32_t i=0;i<n;i++)if(!isfinite(values[i])||values[i]<0||values[i]>64)return;
            memcpy(s->base,values,bytes);
        }
        s->last=1.f;
    }
    s->mute=mute;
    s->ready=true;
    if(s->selected)write_gain(s,gain,true);
}
static void node_info(void *data,const struct pw_node_info *info){
    struct stream *s=data;
    if(!(info->change_mask&PW_NODE_CHANGE_MASK_PROPS))return;
    const struct spa_dict *d=info->props;
    const char *name=prop(d,"node.name"), *binary=prop(d,"application.process.binary");
    const char *category=prop(d,"media.category");
    s->allowed=!strcmp(prop(d,"media.class"),"Stream/Output/Audio") &&
        (!*category||!strcmp(category,"Playback")) &&
        !spa_atob(prop(d,"stream.capture.sink")) &&
        !spa_atob(prop(d,"node.virtual")) &&
        !*prop(d,"node.link-group") && !*prop(d,"loopback.name") &&
        !strstr(name,"loopback") && strcmp(binary,"pw-loopback") &&
        strcmp(binary,"tuxintosh-audio") && strcmp(binary,"tuxintosh") &&
        strcmp(binary,"apfelkern-audio") && strcmp(binary,"apfelkern");
    copy_token(s->token,d);
    s->pid=number(prop(d,"application.process.id"));
    s->client=(uint32_t)number(prop(d,"client.id"));
    refresh(s);
}
static const struct pw_node_events node_events={
    PW_VERSION_NODE_EVENTS,.info=node_info,.param=node_param
};
static void client_info(void *data,const struct pw_client_info *info){
    struct client *c=data;
    if(!(info->change_mask&PW_CLIENT_CHANGE_MASK_PROPS))return;
    const struct spa_dict *d=info->props;
    copy_token(c->token,d);
    c->peer_pid=number(prop(d,"pipewire.sec.pid"));
    c->app_pid=number(prop(d,"application.process.id"));
    struct stream *s;
    spa_list_for_each(s,&streams,link)if(s->client==c->id)refresh(s);
}
static const struct pw_client_events client_events={
    PW_VERSION_CLIENT_EVENTS,.info=client_info
};
static void global(void *data,uint32_t id,uint32_t permissions,
                   const char *type,uint32_t version,const struct spa_dict *props){
    if(exiting || !(permissions&PW_PERM_R))return;
    if(!strcmp(type,PW_TYPE_INTERFACE_Link)){
        // Only endpoint IDs. No link proxy or access to the audio.
        int destination=number(prop(props,"link.input.node"));
        int source=number(prop(props,"link.output.node"));
        if(source<=0 || destination<=0)return;
        struct route *r=calloc(1,sizeof(*r));
        if(!r)return;
        r->id=id;r->source=(uint32_t)source;r->destination=(uint32_t)destination;
        spa_list_append(&routes,&r->link);
        struct stream *s;
        spa_list_for_each(s,&streams,link)if(s->id==r->source)refresh(s);
        return;
    }
    if(!strcmp(type,PW_TYPE_INTERFACE_Node)){
        const char *name=prop(props,"node.name");
        if(valid_sink(name) && !strcmp(prop(props,"media.class"),"Audio/Sink")){
            struct sink *sink=calloc(1,sizeof(*sink));
            if(!sink)return;
            sink->id=id;
            memcpy(sink->name,name,sizeof(sink->name));
            spa_list_append(&sinks,&sink->link);
            if(approved(id))rematch();
            return;
        }
        if(strcmp(prop(props,"media.class"),"Stream/Output/Audio") ||
           !(permissions&PW_PERM_W) || !(permissions&PW_PERM_X))return;
        struct stream *s=calloc(1,sizeof(*s));
        if(!s)return;
        s->node=pw_registry_bind(registry,id,type,SPA_MIN(version,(uint32_t)PW_VERSION_NODE),0);
        if(!s->node){free(s);return;}
        s->id=id;
        spa_list_append(&streams,&s->link);
        pw_node_add_listener(s->node,&s->hook,&node_events,s);
    } else if(!strcmp(type,PW_TYPE_INTERFACE_Client)){
        struct client *c=calloc(1,sizeof(*c));
        if(!c)return;
        c->proxy=pw_registry_bind(registry,id,type,SPA_MIN(version,(uint32_t)PW_VERSION_CLIENT),0);
        if(!c->proxy){free(c);return;}
        c->id=id;
        spa_list_append(&clients,&c->link);
        pw_client_add_listener(c->proxy,&c->hook,&client_events,c);
    }
}
static void removed(void *data,uint32_t id){
    struct stream *s;
    struct client *c;
    struct route *r,*tmp;
    bool changed=false;
    spa_list_for_each_safe(r,tmp,&routes,link){
        if(r->id!=id && r->destination!=id && r->source!=id)continue;
        if(r->source!=id && approved(r->destination))changed=true;
        spa_list_remove(&r->link);
        free(r);
    }
    struct sink *sink;
    spa_list_for_each(sink,&sinks,link)if(sink->id==id){
        spa_list_remove(&sink->link);
        free(sink);
        break;
    }
    if(changed && !exiting && route_seq<0){
        route_seq=pw_core_sync(core,PW_ID_CORE,0);
        if(route_seq<0)rematch();
    }
    spa_list_for_each(s,&streams,link) if(s->id==id){
        spa_hook_remove(&s->hook);spa_list_remove(&s->link);
        pw_proxy_destroy((struct pw_proxy*)s->node);free(s);return;
    }
    spa_list_for_each(c,&clients,link) if(c->id==id){
        spa_hook_remove(&c->hook);spa_list_remove(&c->link);
        pw_proxy_destroy((struct pw_proxy*)c->proxy);free(c);return;
    }
}
static const struct pw_registry_events registry_events={
    PW_VERSION_REGISTRY_EVENTS,.global=global,.global_remove=removed
};
static void stop_timeout(void *d,uint64_t expirations){pw_main_loop_quit(mainloop);}
static void finish(void *data,int sig){
    if(exiting)return;
    exiting=true;
    rematch();
    done_seq=pw_core_sync(core,PW_ID_CORE,0);
    struct timespec ts={0,400000000};
    pw_loop_update_timer(loop,timer,&ts,NULL,false);
}
static void core_done(void *data,uint32_t id,int seq){
    if(!exiting && id==PW_ID_CORE && route_seq>=0 && route_seq==seq){
        route_seq=-1;
        rematch();
    }
    if(exiting && id==PW_ID_CORE && done_seq==seq)pw_main_loop_quit(mainloop);
}
static void core_error(void *data,uint32_t id,int seq,int res,const char *msg){
    if(id==PW_ID_CORE && res<0)pw_main_loop_quit(mainloop);
}
static const struct pw_core_events core_events={
    PW_VERSION_CORE_EVENTS,.done=core_done,.error=core_error
};
static void command(char *line){
    if(line[0]=='G' && line[1]==' '){
        char *end;
        float v=strtof(line+2,&end);
        if(end==line+2||*end || !isfinite(v)||v<0||v>1 || v==gain)return;
        gain=v;
        struct stream *s;
        spa_list_for_each(s,&streams,link)
            if(s->selected && s->ready)write_gain(s,gain,false);
        return;
    }
    struct identity a={0};
    int used=0;
    if(sscanf(line,"A %96[0-9a-f] %d %llu%n",a.token,&a.pid,&a.birth,&used)==3 && a.pid>1){
        if(line[used]==' ' && valid_sink(line+used+1))
            memcpy(a.sink,line+used+1,sizeof(a.sink));
        for(size_t i=0;i<napps;i++)if(!strcmp(a.token,apps[i].token)){apps[i]=a;rematch();return;}
        if(napps<MAX_APPS){apps[napps++]=a;rematch();}
    }else if(sscanf(line,"R %96[0-9a-f]%n",a.token,&used)==1 && !line[used]){
        for(size_t i=0;i<napps;i++)if(!strcmp(a.token,apps[i].token)){
            apps[i]=apps[--napps];rematch();return;
        }
    }
}
static void input(void *data,int fd,uint32_t mask){
    static char buf[256];
    static size_t used=0;
    char block[4096];
    ssize_t n;
    if(exiting)return;
    do n=read(fd,block,sizeof block);while(n<0&&errno==EINTR);
    if(n<=0){if(!n||errno!=EAGAIN)finish(NULL,0);return;}
    for(ssize_t i=0;i<n;i++){
        if(block[i]=='\n'){if(used<sizeof buf){buf[used]=0;command(buf);}used=0;}
        else if(used<sizeof buf)buf[used++]=block[i];
    }
}
int main(int argc,char **argv){
    pw_init(&argc,&argv);
    spa_list_init(&streams);spa_list_init(&clients);spa_list_init(&routes);
    spa_list_init(&sinks);
    shared_sink=getenv("TUX_PLAYBACK_SINK");
    if(!valid_sink(shared_sink))shared_sink=NULL;
    mainloop=pw_main_loop_new(NULL);
    if(!mainloop)return 1;
    loop=pw_main_loop_get_loop(mainloop);
    struct pw_context *ctx=pw_context_new(loop,NULL,0);
    if(!ctx)return 1;
    core=pw_context_connect(ctx,NULL,0);
    if(!core)return 1;
    struct spa_hook reg_hook,core_hook;
    pw_core_add_listener(core,&core_hook,&core_events,NULL);
    registry=pw_core_get_registry(core,PW_VERSION_REGISTRY,0);
    if(!registry)return 1;
    pw_registry_add_listener(registry,&reg_hook,&registry_events,NULL);
    timer=pw_loop_add_timer(loop,stop_timeout,NULL);
    command_source=pw_loop_add_io(loop,STDIN_FILENO,SPA_IO_IN|SPA_IO_HUP|SPA_IO_ERR,false,input,NULL);
    if(!timer||!command_source)return 1;
    pw_loop_add_signal(loop,SIGTERM,finish,NULL);
    pw_loop_add_signal(loop,SIGINT,finish,NULL);
    pw_main_loop_run(mainloop);
    // This private client is an exec-only worker. No PipeWire daemon state
    // or virtual nodes are created. All descriptors close on process exit.
    return exiting?0:1;
}
