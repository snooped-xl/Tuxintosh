// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "xdg-activation.h"
#include <QUuid>
#include <QPointer>
#include <QElapsedTimer>
#include <functional>

// Activation is local to a single application display. Tokens are single-use,
// short-lived, issued only to the focused client after a real input event.
class Activation {
    struct Token {
        Activation* owner;
        QPointer<QWaylandSurface> source;
        uint32_t serial=0;
        bool committed=false;
    };
    wl_global* global=nullptr;
    wl_display* display=nullptr;
    QElapsedTimer lastGesture;
    QPointer<QWaylandSurface> source;
    QByteArray grant;
    std::function<QWaylandSurface*()> focused;
    std::function<void(QWaylandSurface*)> raise;
    static void destroy(wl_client*,wl_resource* r){wl_resource_destroy(r);}
    static Token* editable(wl_resource* r){
        auto* t=static_cast<Token*>(wl_resource_get_user_data(r));
        if(!t->committed)return t;
        wl_resource_post_error(r,XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,"token already committed");
        return nullptr;
    }
    static void serial(wl_client*,wl_resource* r,uint32_t number,wl_resource*){
        if(auto* t=editable(r))t->serial=number;
    }
    static void app(wl_client*,wl_resource* r,const char*){(void)editable(r);}
    static void origin(wl_client*,wl_resource* r,wl_resource* surface){
        if(auto* t=editable(r))t->source=QWaylandSurface::fromResource(surface);
    }
    static void commit(wl_client* c,wl_resource* r){
        auto* t=editable(r);if(!t)return;
        t->committed=true;
        auto* owner=t->owner;
        auto* window=owner->focused();
        const auto random=QUuid::createUuid().toByteArray(QUuid::WithoutBraces);
        if(window && window->waylandClient()==c && (!t->source || t->source==window) &&
           owner->lastGesture.isValid() && owner->lastGesture.elapsed()<5000 &&
           t->serial && uint32_t(wl_display_get_serial(owner->display)-t->serial)<512){
            owner->grant=random;owner->source=window;
        }
        xdg_activation_token_v1_send_done(r,random.constData());
    }
    static void makeToken(wl_client* c,wl_resource* mgr,uint32_t id){
        static const struct xdg_activation_token_v1_interface iface{serial,app,origin,commit,destroy};
        auto* r=wl_resource_create(c,&xdg_activation_token_v1_interface,1,id);
        if(!r){wl_client_post_no_memory(c);return;}
        auto* t=new Token{};
        t->owner=static_cast<Activation*>(wl_resource_get_user_data(mgr));
        wl_resource_set_implementation(r,&iface,t,[](wl_resource* ptr){delete static_cast<Token*>(wl_resource_get_user_data(ptr));});
    }
    static void activate(wl_client*,wl_resource* mgr,const char* value,wl_resource* target){
        auto* owner=static_cast<Activation*>(wl_resource_get_user_data(mgr));
        if(owner->grant.isEmpty() || owner->grant!=value)return;
        owner->grant.clear();
        if(!owner->source || owner->source!=owner->focused() || owner->lastGesture.elapsed()>=5000)return;
        owner->raise(QWaylandSurface::fromResource(target));
    }
    static void bind(wl_client* c,void* ptr,uint32_t,uint32_t id){
        static const struct xdg_activation_v1_interface iface{destroy,makeToken,activate};
        auto* r=wl_resource_create(c,&xdg_activation_v1_interface,1,id);
        if(!r){wl_client_post_no_memory(c);return;}
        wl_resource_set_implementation(r,&iface,ptr,nullptr);
    }
public:
    void setup(wl_display* d,std::function<QWaylandSurface*()> get,std::function<void(QWaylandSurface*)> send){
        display=d;focused=std::move(get);raise=std::move(send);
        global=wl_global_create(display,&xdg_activation_v1_interface,1,this,bind);
    }
    void gesture(){lastGesture.start();grant.clear();}
    void cancel(){lastGesture.invalidate();grant.clear();}
    ~Activation(){if(global)wl_global_destroy(global);}
};
