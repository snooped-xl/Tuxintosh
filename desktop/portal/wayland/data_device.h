// SPDX-License-Identifier: GPL-3.0-or-later
// Spec-compliant wl_data_device_manager (v1-v3) replacing QtWaylandCompositor's
// v1-only implementation, which hardcodes wl_data_source/wl_data_offer to v1
// and causes protocol errors (invalid method) on v3 clients such as Chromium,
// Electron, GLFW/kitty, GTK4 and Qt6 during drag-and-drop.
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QPointF>
#include <QtCore/QPointer>
#include <QtWaylandCompositor/QWaylandCompositor>
#include <QtWaylandCompositor/QWaylandSurface>
#include <wayland-server.h>
#include <algorithm>
#include <cstring>
#include <functional>
#include <unistd.h>
#include <vector>

class DataDeviceBridge {
    static constexpr uint32_t kAllActions =
        WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY |
        WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE |
        WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;

    struct Source;
    struct Offer;
    struct Device;

    struct SurfaceWatch : wl_listener {
        wl_resource* resource = nullptr;
        std::function<void()> onDestroy;
        SurfaceWatch() {
            notify = [](wl_listener* l, void*) {
                auto* self = static_cast<SurfaceWatch*>(l);
                wl_list_remove(&self->link);
                self->resource = nullptr;
                auto cb = std::move(self->onDestroy);
                if (cb) cb();
            };
        }
        void reset(wl_resource* res = nullptr, std::function<void()> cb = {}) {
            if (resource) wl_list_remove(&link);
            resource = res;
            onDestroy = std::move(cb);
            if (resource) wl_resource_add_destroy_listener(resource, this);
        }
        ~SurfaceWatch() { reset(); }
    };

    struct Source {
        DataDeviceBridge* bridge = nullptr;
        wl_resource* resource = nullptr;
        wl_client* client = nullptr;
        std::vector<QByteArray> mimes;
        uint32_t actions = 0;
        bool actionsSet = false;
        bool usedForDnd = false;
        bool dropped = false;
        bool accepted = false;
        uint32_t currentAction = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    };

    struct Offer {
        DataDeviceBridge* bridge = nullptr;
        wl_resource* resource = nullptr;
        Source* source = nullptr;
        bool inDrag = false;
        bool dropped = false;
        bool accepted = false;
        bool finished = false;
        uint32_t actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        uint32_t preferred = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        uint32_t chosen = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    };

    struct Device {
        DataDeviceBridge* bridge = nullptr;
        wl_resource* resource = nullptr;
        wl_client* client = nullptr;
    };

    wl_global* global_ = nullptr;
    QWaylandCompositor* comp_ = nullptr;
    std::vector<Device*> devices_;
    std::vector<Offer*> offers_;
    Source* selectionSource_ = nullptr;

    // Active drag state.
    bool dragging_ = false;
    bool hasSource_ = false;
    Source* dragSource_ = nullptr;
    QPointer<QWaylandSurface> dragOrigin_;
    QPointer<QWaylandSurface> dragTarget_;
    Device* dragTargetDevice_ = nullptr;
    Offer* dragOffer_ = nullptr;
    SurfaceWatch iconWatch_;

    std::function<bool(QWaylandSurface* origin)> validateDrag_;
    std::function<void(wl_client* client, wl_resource* source,
                       const std::vector<QByteArray>& mimes)> onSelection_;

    static uint32_t pickAction(uint32_t src, uint32_t dst, uint32_t pref) {
        const uint32_t matched = src & dst;
        if (!matched) return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
        if (pref && (matched & pref)) return pref;
        if (matched & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        if (matched & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE) return WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
        if (matched & WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) return WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    }

    void updateNegotiatedAction(Offer* offer) {
        if (!offer || !offer->source || !offer->inDrag) return;
        Source* src = offer->source;
        const int srcVer = wl_resource_get_version(src->resource);
        const int offerVer = wl_resource_get_version(offer->resource);
        const uint32_t srcActs = srcVer >= 3
            ? src->actions
            : uint32_t(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
        const uint32_t dstActs = offerVer >= 3
            ? offer->actions
            : uint32_t(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
        const uint32_t pref = offerVer >= 3
            ? offer->preferred
            : uint32_t(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
        const uint32_t next = pickAction(srcActs, dstActs, pref);
        if (offerVer >= 3 && offer->chosen != next) {
            offer->chosen = next;
            wl_data_offer_send_action(offer->resource, next);
        } else {
            offer->chosen = next;
        }
        if (srcVer >= 3 && src->currentAction != next) {
            src->currentAction = next;
            wl_data_source_send_action(src->resource, next);
        } else {
            src->currentAction = next;
        }
    }

    Device* deviceForClient(wl_client* client) const {
        if (!client) return nullptr;
        for (Device* d : devices_) {
            if (d->client == client) return d;
        }
        return nullptr;
    }

    void leaveDragTarget() {
        if (dragTargetDevice_ && dragTargetDevice_->resource) {
            wl_data_device_send_leave(dragTargetDevice_->resource);
        }
        if (dragOffer_) {
            dragOffer_->inDrag = false;
            if (!dragOffer_->dropped) dragOffer_->source = nullptr;
            dragOffer_ = nullptr;
        }
        dragTarget_ = nullptr;
        dragTargetDevice_ = nullptr;
    }

    // ---- wl_data_offer implementation ----
    static void offerAccept(wl_client*, wl_resource* res, uint32_t, const char* mime) {
        auto* offer = static_cast<Offer*>(wl_resource_get_user_data(res));
        if (!offer || !offer->source) return;
        offer->accepted = (mime != nullptr);
        offer->source->accepted = offer->accepted;
        wl_data_source_send_target(offer->source->resource, mime);
    }

    static void offerReceive(wl_client*, wl_resource* res, const char* mime, int32_t fd) {
        auto* offer = static_cast<Offer*>(wl_resource_get_user_data(res));
        if (offer && offer->source && offer->source->resource && mime) {
            wl_data_source_send_send(offer->source->resource, mime, fd);
        }
        close(fd);
    }

    static void offerDestroy(wl_client*, wl_resource* res) {
        wl_resource_destroy(res);
    }

    static void offerFinish(wl_client*, wl_resource* res) {
        auto* offer = static_cast<Offer*>(wl_resource_get_user_data(res));
        if (!offer || offer->finished) return;
        offer->finished = true;
        if (offer->source && offer->source->resource &&
            wl_resource_get_version(offer->source->resource) >= WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION) {
            wl_data_source_send_dnd_finished(offer->source->resource);
        }
        offer->source = nullptr;
    }

    static void offerSetActions(wl_client*, wl_resource* res, uint32_t dndActions, uint32_t preferredAction) {
        auto* offer = static_cast<Offer*>(wl_resource_get_user_data(res));
        if (!offer) return;
        if (dndActions & ~kAllActions) {
            wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_ACTION_MASK, "invalid action mask");
            return;
        }
        if (preferredAction &&
            preferredAction != WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY &&
            preferredAction != WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE &&
            preferredAction != WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) {
            wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_ACTION, "invalid preferred action");
            return;
        }
        offer->actions = dndActions;
        offer->preferred = preferredAction;
        if (offer->bridge) offer->bridge->updateNegotiatedAction(offer);
    }

    static void offerResourceDestroyed(wl_resource* res) {
        auto* offer = static_cast<Offer*>(wl_resource_get_user_data(res));
        if (!offer) return;
        if (offer->bridge) {
            auto& b = *offer->bridge;
            if (b.dragOffer_ == offer) b.dragOffer_ = nullptr;
            if (offer->dropped && !offer->finished && offer->source && offer->source->resource) {
                wl_data_source_send_cancelled(offer->source->resource);
            }
            b.offers_.erase(std::remove(b.offers_.begin(), b.offers_.end(), offer), b.offers_.end());
        }
        delete offer;
    }

    static const struct wl_data_offer_interface kOfferImpl;

    // ---- wl_data_source implementation ----
    static void sourceOffer(wl_client*, wl_resource* res, const char* mime) {
        auto* src = static_cast<Source*>(wl_resource_get_user_data(res));
        if (!src || !mime || !*mime) return;
        if (src->mimes.size() < 128) src->mimes.emplace_back(mime);
    }

    static void sourceDestroy(wl_client*, wl_resource* res) {
        wl_resource_destroy(res);
    }

    static void sourceSetActions(wl_client*, wl_resource* res, uint32_t dndActions) {
        auto* src = static_cast<Source*>(wl_resource_get_user_data(res));
        if (!src) return;
        if (src->actionsSet) {
            wl_resource_post_error(res, WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK, "actions already set");
            return;
        }
        if (dndActions & ~kAllActions) {
            wl_resource_post_error(res, WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK, "invalid action mask");
            return;
        }
        src->actions = dndActions;
        src->actionsSet = true;
    }

    static void sourceResourceDestroyed(wl_resource* res) {
        auto* src = static_cast<Source*>(wl_resource_get_user_data(res));
        if (!src) return;
        if (src->bridge) {
            auto& b = *src->bridge;
            if (b.selectionSource_ == src) b.selectionSource_ = nullptr;
            for (Offer* o : b.offers_) {
                if (o->source == src) o->source = nullptr;
            }
            if (b.dragSource_ == src) {
                b.dragSource_ = nullptr;
                b.leaveDragTarget();
                b.dragging_ = false;
                b.hasSource_ = false;
                b.dragOrigin_ = nullptr;
                b.iconWatch_.reset();
            }
        }
        delete src;
    }

    static const struct wl_data_source_interface kSourceImpl;

    // ---- wl_data_device implementation ----
    static void deviceStartDrag(wl_client* client, wl_resource* res,
                                wl_resource* sourceRes, wl_resource* originRes,
                                wl_resource* iconRes, uint32_t) {
        auto* dev = static_cast<Device*>(wl_resource_get_user_data(res));
        if (!dev || !dev->bridge) return;
        auto& b = *dev->bridge;
        b.cancelDrag();

        Source* src = nullptr;
        if (sourceRes) {
            if (!wl_resource_instance_of(sourceRes, &wl_data_source_interface, &kSourceImpl)) return;
            src = static_cast<Source*>(wl_resource_get_user_data(sourceRes));
            if (!src || src->client != client) return;
            if (wl_resource_get_version(sourceRes) >= WL_DATA_SOURCE_SET_ACTIONS_SINCE_VERSION &&
                !src->actionsSet) {
                // Per spec, default to COPY if client omitted set_actions or accept 0 safely.
                src->actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
            }
        }

        auto* origin = originRes ? QWaylandSurface::fromResource(originRes) : nullptr;
        if (!origin || origin->waylandClient() != client ||
            (b.validateDrag_ && !b.validateDrag_(origin))) {
            if (src && src->resource) wl_data_source_send_cancelled(src->resource);
            return;
        }

        b.dragging_ = true;
        b.hasSource_ = (src != nullptr);
        b.dragSource_ = src;
        b.dragOrigin_ = origin;
        if (src) {
            src->usedForDnd = true;
            src->dropped = false;
            src->accepted = false;
            src->currentAction = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
        }
        // Track icon surface lifetime without claiming a conflicting Qt role.
        if (iconRes) {
            b.iconWatch_.reset(iconRes, [] {});
        } else {
            b.iconWatch_.reset();
        }
    }

    static void deviceSetSelection(wl_client* client, wl_resource* res,
                                   wl_resource* sourceRes, uint32_t) {
        auto* dev = static_cast<Device*>(wl_resource_get_user_data(res));
        if (!dev || !dev->bridge) return;
        auto& b = *dev->bridge;
        Source* next = nullptr;
        if (sourceRes) {
            if (!wl_resource_instance_of(sourceRes, &wl_data_source_interface, &kSourceImpl)) return;
            next = static_cast<Source*>(wl_resource_get_user_data(sourceRes));
            if (!next || next->client != client) return;
        }
        if (b.selectionSource_ && b.selectionSource_ != next && b.selectionSource_->resource) {
            wl_data_source_send_cancelled(b.selectionSource_->resource);
        }
        b.selectionSource_ = next;
        if (b.onSelection_) {
            static const std::vector<QByteArray> empty;
            b.onSelection_(client, next ? next->resource : nullptr, next ? next->mimes : empty);
        }
    }

    static void deviceRelease(wl_client*, wl_resource* res) {
        wl_resource_destroy(res);
    }

    static void deviceResourceDestroyed(wl_resource* res) {
        auto* dev = static_cast<Device*>(wl_resource_get_user_data(res));
        if (!dev) return;
        if (dev->bridge) {
            auto& b = *dev->bridge;
            if (b.dragTargetDevice_ == dev) {
                b.dragTargetDevice_ = nullptr;
                b.dragTarget_ = nullptr;
                if (b.dragOffer_) {
                    b.dragOffer_->inDrag = false;
                    b.dragOffer_ = nullptr;
                }
            }
            b.devices_.erase(std::remove(b.devices_.begin(), b.devices_.end(), dev), b.devices_.end());
        }
        delete dev;
    }

    static const struct wl_data_device_interface kDeviceImpl;

    // ---- wl_data_device_manager implementation ----
    static void mgrCreateDataSource(wl_client* client, wl_resource* res, uint32_t id) {
        auto* bridge = static_cast<DataDeviceBridge*>(wl_resource_get_user_data(res));
        const int version = wl_resource_get_version(res);
        wl_resource* r = wl_resource_create(client, &wl_data_source_interface, version, id);
        if (!r) {
            wl_client_post_no_memory(client);
            return;
        }
        auto* src = new Source{bridge, r, client, {}, 0, false, false, false, false,
                               WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE};
        wl_resource_set_implementation(r, &kSourceImpl, src, sourceResourceDestroyed);
    }

    static void mgrGetDataDevice(wl_client* client, wl_resource* res, uint32_t id, wl_resource*) {
        auto* bridge = static_cast<DataDeviceBridge*>(wl_resource_get_user_data(res));
        const int version = wl_resource_get_version(res);
        wl_resource* r = wl_resource_create(client, &wl_data_device_interface, version, id);
        if (!r) {
            wl_client_post_no_memory(client);
            return;
        }
        auto* dev = new Device{bridge, r, client};
        bridge->devices_.push_back(dev);
        wl_resource_set_implementation(r, &kDeviceImpl, dev, deviceResourceDestroyed);
    }

    static void mgrRelease(wl_client*, wl_resource* res) {
        wl_resource_destroy(res);
    }

    static const struct wl_data_device_manager_interface kMgrImpl;

    static void bindManager(wl_client* client, void* data, uint32_t version, uint32_t id) {
        auto* bridge = static_cast<DataDeviceBridge*>(data);
        wl_resource* r = wl_resource_create(client, &wl_data_device_manager_interface,
                                            static_cast<int>(std::min<uint32_t>(version, 3)), id);
        if (!r) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(r, &kMgrImpl, bridge, nullptr);
    }

public:
    wl_global* global() const { return global_; }
    bool active() const { return dragging_; }
    QWaylandSurface* origin() const { return dragOrigin_.data(); }
    QWaylandSurface* target() const { return dragTarget_.data(); }

    void setup(QWaylandCompositor* comp,
               std::function<bool(QWaylandSurface*)> validateDrag,
               std::function<void(wl_client*, wl_resource*, const std::vector<QByteArray>&)> onSelection) {
        comp_ = comp;
        validateDrag_ = std::move(validateDrag);
        onSelection_ = std::move(onSelection);
        global_ = wl_global_create(comp->display(), &wl_data_device_manager_interface, 3, this, bindManager);
    }

    void cancelSelectionForClient(wl_client* client) {
        if (selectionSource_ && selectionSource_->client == client && selectionSource_->resource) {
            wl_resource* prev = selectionSource_->resource;
            selectionSource_ = nullptr;
            wl_data_source_send_cancelled(prev);
        }
    }

    void dragTo(QWaylandSurface* target, const QPointF& pt, bool drop) {
        if (!dragging_) return;
        if (!dragOrigin_ || (hasSource_ && !dragSource_)) {
            cancelDrag();
            return;
        }
        Device* dev = target ? deviceForClient(target->waylandClient()) : nullptr;
        if (!target || !target->resource() || !dev ||
            (!hasSource_ && target->waylandClient() != dragOrigin_->waylandClient())) {
            leaveDragTarget();
            if (drop) cancelDrag();
            return;
        }

        const wl_fixed_t x = wl_fixed_from_double(pt.x());
        const wl_fixed_t y = wl_fixed_from_double(pt.y());
        if (target != dragTarget_ || dev != dragTargetDevice_) {
            leaveDragTarget();
            dragTarget_ = target;
            dragTargetDevice_ = dev;
            wl_resource* offerRes = nullptr;
            if (hasSource_ && dragSource_) {
                const int devVer = wl_resource_get_version(dev->resource);
                offerRes = wl_resource_create(dev->client, &wl_data_offer_interface, devVer, 0);
                if (!offerRes) {
                    wl_client_post_no_memory(dev->client);
                    cancelDrag();
                    return;
                }
                auto* offer = new Offer{this, offerRes, dragSource_, true, false, false, false,
                                        WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
                                        WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
                                        WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE};
                offers_.push_back(offer);
                dragOffer_ = offer;
                wl_resource_set_implementation(offerRes, &kOfferImpl, offer, offerResourceDestroyed);
                wl_data_device_send_data_offer(dev->resource, offerRes);
                for (const auto& mime : dragSource_->mimes) {
                    wl_data_offer_send_offer(offerRes, mime.constData());
                }
                if (devVer >= WL_DATA_OFFER_SOURCE_ACTIONS_SINCE_VERSION) {
                    const uint32_t srcActs =
                        wl_resource_get_version(dragSource_->resource) >= 3
                            ? dragSource_->actions
                            : uint32_t(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
                    wl_data_offer_send_source_actions(offerRes, srcActs);
                }
                updateNegotiatedAction(offer);
            }
            wl_data_device_send_enter(dev->resource, comp_->nextSerial(),
                                      target->resource(), x, y, offerRes);
        }
        wl_data_device_send_motion(dev->resource, comp_->currentTimeMsecs(), x, y);

        if (drop) {
            Source* src = dragSource_;
            Offer* offer = dragOffer_;
            const bool canDrop = !hasSource_ ||
                (src && offer && offer->accepted &&
                 (wl_resource_get_version(src->resource) < 3 ||
                  offer->chosen != WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE));
            if (canDrop) {
                if (src) src->dropped = true;
                if (offer) offer->dropped = true;
                wl_data_device_send_drop(dev->resource);
                if (src && src->resource &&
                    wl_resource_get_version(src->resource) >= WL_DATA_SOURCE_DND_DROP_PERFORMED_SINCE_VERSION) {
                    wl_data_source_send_dnd_drop_performed(src->resource);
                }
            } else if (src && src->resource) {
                wl_data_source_send_cancelled(src->resource);
            }
            leaveDragTarget();
            dragging_ = false;
            hasSource_ = false;
            dragSource_ = nullptr;
            dragOrigin_ = nullptr;
            iconWatch_.reset();
        }
    }

    void cancelDrag() {
        leaveDragTarget();
        if (dragging_ && dragSource_ && dragSource_->resource) {
            wl_data_source_send_cancelled(dragSource_->resource);
        }
        dragging_ = false;
        hasSource_ = false;
        dragSource_ = nullptr;
        dragOrigin_ = nullptr;
        iconWatch_.reset();
    }

    void surfaceUnpublished(QWaylandSurface* surface) {
        if (!dragging_ || !surface) return;
        if (dragOrigin_ == surface || dragTarget_ == surface) cancelDrag();
    }

    ~DataDeviceBridge() {
        cancelDrag();
        for (Device* d : devices_) d->bridge = nullptr;
        for (Offer* o : offers_) o->bridge = nullptr;
        if (selectionSource_) selectionSource_->bridge = nullptr;
        if (global_) wl_global_destroy(global_);
    }
};

inline const struct wl_data_offer_interface DataDeviceBridge::kOfferImpl = {
    offerAccept,
    offerReceive,
    offerDestroy,
    offerFinish,
    offerSetActions,
};

inline const struct wl_data_source_interface DataDeviceBridge::kSourceImpl = {
    sourceOffer,
    sourceDestroy,
    sourceSetActions,
};

inline const struct wl_data_device_interface DataDeviceBridge::kDeviceImpl = {
    deviceStartDrag,
    deviceSetSelection,
    deviceRelease,
};

inline const struct wl_data_device_manager_interface DataDeviceBridge::kMgrImpl = {
    .create_data_source = mgrCreateDataSource,
    .get_data_device = mgrGetDataDevice,
#ifdef WL_DATA_DEVICE_MANAGER_RELEASE_SINCE_VERSION
    .release = mgrRelease,
#endif
};
