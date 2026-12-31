// SPDX-License-Identifier: GPL-3.0-or-later
// Offline graph events only. Replace all stream and core writes with counters.
#include <assert.h>
#include <pipewire/pipewire.h>
#include <spa/param/props.h>
#include <spa/pod/iter.h>
#include <stdio.h>
#include <string.h>

struct observed {
    float level[2];
    unsigned writes;
    bool muted;
};
static int record(struct pw_node *node, uint32_t id, uint32_t flags, const struct spa_pod *pod) {
    struct observed *o=(void *)node;
    assert(id==SPA_PARAM_Props && flags==0);
    const struct spa_pod_prop *v=spa_pod_find_prop(pod,NULL,SPA_PROP_softVolumes);
    const struct spa_pod_prop *m=spa_pod_find_prop(pod,NULL,SPA_PROP_softMute);
    assert(v && m && !spa_pod_find_prop(pod,NULL,SPA_PROP_channelVolumes));
    assert(spa_pod_copy_array(&v->value,SPA_TYPE_Float,o->level,2)==2);
    assert(spa_pod_get_bool(&m->value,&o->muted)==0);
    o->writes++;
    return 0;
}
static int seq;
#undef pw_core_sync
#undef pw_node_set_param
#undef pw_node_subscribe_params
#define pw_core_sync(...) (++seq)
#define pw_node_set_param record
#define pw_node_subscribe_params(...) ((void)prop)
#define main volume_main
#include "../volume-pw.c"
#undef main

#define A "tux.playback.0000000000000000000000000000000a"
#define B "tux.playback.1111111111111111111111111111111b"
#define C "tux.playback.2222222222222222222222222222222c"

static void sink_node(unsigned id,const char *name) {
    struct spa_dict_item d[]={{"media.class","Audio/Sink"},{"node.name",name}};
    struct spa_dict dict=SPA_DICT_INIT_ARRAY(d);
    global(NULL,id,PW_PERM_R,PW_TYPE_INTERFACE_Node,0,&dict);
}
static void connect_nodes(unsigned id,const char *src,const char *dst) {
    struct spa_dict_item d[]={{"link.output.node",src},{"link.input.node",dst}};
    struct spa_dict dict=SPA_DICT_INIT_ARRAY(d);
    global(NULL,id,PW_PERM_R,PW_TYPE_INTERFACE_Link,0,&dict);
}
static void playback(struct stream *s,struct observed *o,unsigned id,const char *token) {
    *s=(struct stream){.allowed=true,.ready=true,.node=(void *)o,.id=id,
        .channels=2,.last=1.f,.base={.5f,.25f},.app={.5f,.25f}};
    strcpy(s->token,token);
    spa_list_append(&streams,&s->link);
}
static void levels(struct observed *o,float scale) {
    assert(o->writes && o->level[0]==.5f*scale && o->level[1]==.25f*scale);
}
static void settled(void) {
    assert(route_seq>=0);
    core_done(NULL,PW_ID_CORE,route_seq);
    assert(route_seq==-1);
}
int main(void) {
    spa_list_init(&streams);spa_list_init(&clients);spa_list_init(&routes);spa_list_init(&sinks);
    struct stream a,b,g;
    struct observed oa={0},ob={0},og={0};
    playback(&a,&oa,100,"aa");playback(&b,&ob,101,"bb");
    playback(&g,&og,102,"ff"); // unrelated GNOME stream
    assert(!valid_sink(NULL)&&!valid_sink("")&&!valid_sink("tux.playback.foo"));
    assert(!valid_sink(A "0")&&!valid_sink(A "\n")&&valid_sink(B));
    command("G 0.25");
    command("A aa 234 12");
    levels(&oa,.25f);assert(!ob.writes && !og.writes);
    // Legacy shared fallback, late node and link, and a second channel.
    shared_sink=C;
    connect_nodes(3,"100","12");sink_node(12,C);connect_nodes(4,"100","12");
    levels(&oa,1.f);
    unsigned initial=oa.writes;
    removed(NULL,3);settled();
    assert(oa.writes==initial);
    // Early link before registration and before the sink announcement.
    connect_nodes(5,"101","11");sink_node(11,B);command("A bb 235 13 " B);
    assert(!ob.writes && !b.selected && via_mac(101));
    sink_node(10,A);command("A aa 234 12 " A);
    removed(NULL,4);connect_nodes(6,"100","10");settled();
    assert(oa.writes==initial && !ob.writes);
    // Rapid move between two authorized outputs in either event order.
    for(int i=0;i<250;i++){
        removed(NULL,6);connect_nodes(7,"100","11");
        connect_nodes(6,"100","10");removed(NULL,7);
        settled();
    }
    assert(oa.writes==initial && !ob.writes);
    // Moves to a direct output must pick up the latest gain and mute.
    removed(NULL,6);connect_nodes(6,"100","22");command("G 0");
    assert(!a.selected && oa.writes==initial);
    settled();levels(&oa,0.f);assert(!ob.writes);
    command("G 0.5");levels(&oa,.5f);
    removed(NULL,6);connect_nodes(6,"100","11");levels(&oa,1.f);
    assert(!a.selected);
    // A token's sink grant is a set member, renewed or removed atomically.
    command("A aa 234 12 " B);command("A bb 235 13");
    assert(!b.selected && !a.selected);
    command("A aa 234 12 " B " extra");levels(&oa,.5f);levels(&ob,.5f);
    command("A aa 234 12 " A);command("A bb 235 13 " B);
    levels(&oa,1.f);levels(&ob,1.f);
    // A sink disappears before link removal. Reusing its number does not
    // revive stale links. A lookalike name must never bypass host gain.
    removed(NULL,11);sink_node(11,B);settled();
    assert(!via_mac(100)&&!via_mac(101));levels(&oa,.5f);levels(&ob,.5f);
    removed(NULL,5);removed(NULL,6);sink_node(14,A "1");
    connect_nodes(5,"100","14");connect_nodes(6,"101","11");connect_nodes(7,"102","11");
    levels(&oa,.5f);levels(&ob,1.f);assert(!og.writes);
    // Removing a token releases both its grant and its stream. GNOME
    // stays untouched, and teardown restores the remaining user's balance.
    command("R bb");assert(!b.selected && !via_mac(101));
    command("G 0.125");levels(&oa,.125f);levels(&ob,1.f);
    command("R aa");levels(&oa,1.f);assert(!og.writes && !napps);
    command("A aa 234 12");levels(&oa,.125f);
    exiting=true;rematch();levels(&oa,1.f);
    for(unsigned id=1;id<=22;id++)removed(NULL,id);
    assert(spa_list_is_empty(&routes)&&spa_list_is_empty(&sinks));
    assert(!og.writes && !a.touched && !b.touched);
    puts("Synthetic link registration, moves, collisions, mute, isolation and restore passed");
    return 0;
}
