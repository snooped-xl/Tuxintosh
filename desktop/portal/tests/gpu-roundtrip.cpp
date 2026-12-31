// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise direct and staged imports with a synthetic image. This uses two
// Vulkan device instances, no compositor, guest, window or display capture.
#define main unused_broker_entrypoint
#include "../broker/broker.cpp"
#undef main
#include "../layer/completion.hpp"
#include "../layer/direct.hpp"
#include <iostream>

static unsigned fillReplies(int sock) {
    // Limit memory and iterations independently of the host socket defaults.
    int bytes = 4096;
    sys(setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof bytes) == 0, "test send buffer");
    const Ack filler{};
    for (unsigned i = 0; i < 4096; ++i) {
        auto n = send(sock, &filler, sizeof filler, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n == sizeof filler) continue;
        check(i && n < 0 && errno == EAGAIN, "fill test socket");
        return i;
    }
    throw runtime_error("test socket did not apply backpressure");
}
static void drainReplies(int sock, unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        Ack r{};
        check(receive(sock, &r, sizeof r, nullptr) && !r.seq, "drain test socket");
    }
}
static void noReply(int sock) {
    Ack ack{};
    check(recv(sock, &ack, sizeof ack, MSG_DONTWAIT) < 0 && errno == EAGAIN, "unexpected release");
}
static void expectRelease(int sock, unsigned id, unsigned seq) {
    Ack ack{};
    check(receive(sock, &ack, sizeof ack, nullptr) && !memcmp(ack.tag, "REL1", 4) &&
          ack.id == id && ack.seq == seq, "wrong release");
}

static void testDeadlines(Broker& bridge) {
    using namespace std::chrono_literals;
    int pair[2], reader[2];
    constexpr int type = SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK;
    sys(socketpair(AF_UNIX, type, 0, pair) == 0, "deadline producer");
    FD producer(pair[0]), replies(pair[1]);
    sys(socketpair(AF_UNIX, type, 0, reader) == 0, "deadline consumer");
    FD input(reader[0]), output(reader[1]);
    const auto t = Broker::Clock::now();
    auto offer = [&](unsigned session, unsigned view, unsigned seq, int peer,
                     Broker::Clock::time_point stamp) -> Broker::Lease& {
        Frame f{};
        f.session = session;
        f.id = view;
        f.seq = seq;
        FD fd(dup(replies.fd));
        sys(fd.fd >= 0, "deadline descriptor");
        bridge.publish(f, std::move(fd), peer, stamp);
        return bridge.leases.back();
    };
    check(bridge.next_ms(t) == 500, "idle poll");
    auto& held = offer(1, 2, 1, producer.fd, t);
    held.consumer = output.fd;
    auto& old = offer(1, 2, 2, producer.fd, t);
    offer(7, 2, 2, producer.fd, t); // other launch
    offer(1, 3, 2, producer.fd, t); // other view
    offer(1, 2, 2, replies.fd, t);  // other publisher
    check(bridge.next_ms(t) == 150, "unrelated publication shortened idle timer");
    auto& middle = offer(1, 2, 3, producer.fd, t + 10ms);
    auto& latest = offer(1, 2, 4, producer.fd, t + 18ms);
    check(old.retire == t + 36ms && middle.retire == t + 46ms &&
          latest.retire == t + 168ms, "deadline must be relative to original publication");
    for (const auto& lease : bridge.leases)
        if (&lease != &old && &lease != &middle)
            check(lease.retire == lease.expiry, "unrelated or held image expired early");
    check(bridge.next_ms(t + 18ms) == 18 && bridge.next_ms(t + 36ms - 1ns) == 1 &&
          bridge.next_ms(t + 36ms) == 0, "deadline poll must round up");
    bridge.expire(t + 36ms - 1ns);
    noReply(replies.fd);

    // A successful RAW2 just before the deadline wins over the timeout.
    Request request{{'R','A','W','2'}, 1, 2, 2};
    sendfd(output.fd, &request, sizeof request);
    check(bridge.serve(input.fd, true), "deadline claim");
    Response response{};
    FD image;
    check(receive(output.fd, &response, sizeof response, &image) &&
          !memcmp(response.tag, "RAW2", 4) && response.seq == 2, "deadline direct image");
    bridge.expire(t + 36ms);
    check(bridge.leases.size() == 7 && bridge.next_ms(t + 36ms) == 10, "claimed deadline");
    noReply(replies.fd);
    bridge.leases.clear();

    auto& live = offer(1, 2, UINT32_MAX, producer.fd, t);
    offer(1, 2, 1, producer.fd, t + 1ms);
    offer(1, 2, 1, producer.fd, t + 2ms);
    check(bridge.next_ms(t) == 150 && live.retire == t + 150ms,
          "duplicate or wrapped sequence must not supersede");
    bridge.leases.clear();

    auto& busy = offer(1, 2, 11, producer.fd, t);
    busy.consumer = input.fd;
    bridge.expire(t + 2s);
    check(bridge.leases.size() == 1 && bridge.next_ms(t + 2s) > 0, "held frame timeout");
    noReply(replies.fd);
    const auto filled = fillReplies(producer.fd);
    bridge.disconnect(input.fd);
    check(bridge.leases.size() == 1 && busy.releasePending, "lost consumer disconnect release");
    auto retry = busy.retire;
    drainReplies(replies.fd, filled);
    bridge.expire(retry);
    expectRelease(replies.fd, 2, 11);
    check(bridge.leases.empty(), "disconnect retry retained");
    noReply(replies.fd);
    auto& first = offer(9, 8, 1, producer.fd, t);
    auto& second = offer(9, 8, 2, producer.fd, t+14ms);
    auto& third = offer(9, 8, 3, producer.fd, t+28ms);
    check(first.retire==t+36ms && second.retire==t+50ms && third.retire==t+76ms,
          "rapid producer did not bound newest lease");
    first.consumer=second.consumer=third.consumer=input.fd;
    bridge.expire(t+2s);
    check(bridge.leases.size()==3,"retired an in-use buffer");
    noReply(replies.fd);
    bridge.disconnect(producer.fd);
    auto& reset=offer(9,8,4,producer.fd,t+42ms);
    check(reset.retire==reset.expiry,"reconnected producer inherited cadence");
    offer(9,8,5,producer.fd,t+55ms);
    auto& slow=offer(9,8,6,producer.fd,t+92ms);
    check(slow.retire==slow.expiry,"idle producer inherited cadence");
    auto& changed=offer(9,10,7,producer.fd,t+106ms);
    check(changed.retire==changed.expiry,"other view inherited cadence");
    bridge.disconnect(producer.fd);
    std::cerr << "PASS bounded deadlines, isolation, held frames and disconnect retry\n";
}

static void testSkipped(Broker &bridge) {
    int pair[2], reader[2];
    constexpr int type = SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK;
    sys(socketpair(AF_UNIX, type, 0, pair) == 0, "producer pair");
    FD producer(pair[0]), replies(pair[1]);
    sys(socketpair(AF_UNIX, type, 0, reader) == 0, "consumer pair");
    FD input(reader[0]), output(reader[1]);
    auto add = [&](unsigned id, unsigned seq, unsigned session, int peer, int owner) {
        Frame frame{};
        frame.id = id;
        frame.seq = seq;
        frame.session = session;
        FD buffer(dup(replies.fd));
        sys(buffer.fd >= 0, "dup test descriptor");
        bridge.leases.push_back({frame, std::move(buffer), peer, owner,
                                 Broker::Clock::now() + std::chrono::seconds(1)});
    };
    add(1, 1, 4, producer.fd, output.fd);  // still held by GPU
    add(1, 2, 4, producer.fd, -1);         // skipped
    add(2, 3, 4, producer.fd, -1);         // different view
    add(1, 3, 5, producer.fd, -1);         // relaunch
    add(1, 3, 4, replies.fd, -1);          // different producer
    add(1, 4, 4, producer.fd, -1);
    add(1, 5, 4, producer.fd, -1);         // newer
    Request req{{'R', 'A', 'W', '2'}, 4, 1, 4};
    sendfd(output.fd, &req, sizeof req);
    check(bridge.serve(input.fd, true), "claim");
    FD image;
    Response r{};
    check(receive(output.fd, &r, sizeof r, &image) && r.seq == 4, "direct handoff");
    Ack ack{};
    check(receive(replies.fd, &ack, sizeof ack, nullptr) && ack.seq == 2 &&
          !memcmp(ack.tag, "REL1", 4) && bridge.leases.size() == 6, "skipped release");
    check(recv(replies.fd, &ack, sizeof ack, 0) < 0 && errno == EAGAIN, "early release");
    memcpy(req.tag, "DON2", 4);
    sendfd(output.fd, &req, sizeof req);
    check(!bridge.serve(input.fd, true) && receive(replies.fd, &ack, sizeof ack, nullptr) &&
          ack.seq == 4 && bridge.leases.size() == 5, "claimed release");
    bridge.leases.clear();

    // A full acknowledgement socket must leave the skipped frame retryable.
    add(1, 6, 4, producer.fd, -1);
    add(1, 7, 4, producer.fd, input.fd);
    const auto filled = fillReplies(producer.fd);
    bridge.retireSkipped(std::prev(bridge.leases.end()));
    check(bridge.leases.size() == 2, "lost lease during backpressure");
    drainReplies(replies.fd, filled);
    bridge.retireSkipped(std::prev(bridge.leases.end()));
    check(bridge.leases.size() == 1 && receive(replies.fd, &ack, sizeof ack, nullptr) &&
          ack.seq == 6, "skipped retry");
    bridge.leases.clear();
    std::cerr << "PASS skipped frame ownership and release retry\n";
}
// Exercise actual GPU snapshots with injected time, including a saturated
// release queue. The caller verifies the exact bytes exported after expiry.
static FD testSnapshot(Broker& bridge, Frame f, FD fd, Response& info, bool rapid) {
    using namespace std::chrono_literals;
    int pair[2], reader[2];
    constexpr int type = SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK;
    sys(socketpair(AF_UNIX, type, 0, pair) == 0, "snapshot producer");
    FD producer(pair[0]), replies(pair[1]);
    sys(socketpair(AF_UNIX, type, 0, reader) == 0, "snapshot consumer");
    FD input(reader[0]), output(reader[1]);
    const auto t = Broker::Clock::now();
    const auto before = bridge.count;
    if (rapid) {
        f.seq=100;
        bridge.cadence.active(f,producer.fd,t-28ms);
        ++f.seq;
        bridge.cadence.active(f,producer.fd,t-14ms);
        ++f.seq;
        bridge.publish(f,std::move(fd),producer.fd,t);
        bridge.expire(t+48ms-1ns);
        noReply(replies.fd);
        bridge.expire(t+48ms);
        expectRelease(replies.fd,f.id,f.seq);
        check(bridge.count==before+1 && bridge.leases.empty(),"late active frame lost");
        Request req{{'R','A','W','2'},f.session,f.id,f.seq};
        sendfd(output.fd,&req,sizeof req);
        FD snapshot;
        check(bridge.serve(input.fd,true) && receive(output.fd,&info,sizeof info,&snapshot) &&
              !memcmp(info.tag,"GPU2",4) && info.seq==f.seq && bridge.ready.empty(),
              "late active frame request failed");
        bridge.disconnect(producer.fd);
        return snapshot;
    }
    FD newer(dup(fd.fd));
    sys(newer.fd >= 0, "snapshot duplicate");
    bridge.publish(f, std::move(fd), producer.fd, t);
    Frame next = f;
    ++next.seq;
    bridge.publish(next, std::move(newer), producer.fd, t + 10ms);
    const auto filled = fillReplies(producer.fd);
    bridge.expire(t + 36ms);
    check(bridge.count == before + 1 && bridge.ready.size() == 1 && bridge.leases.size() == 2 &&
          bridge.leases.front().releasePending, "superseded snapshot or retry missing");
    // Requests racing the producer's release must use the completed snapshot.
    Request req{{'R','A','W','2'}, f.session, f.id, f.seq};
    sendfd(output.fd, &req, sizeof req);
    check(bridge.serve(input.fd, true), "late snapshot request");
    FD snapshot;
    check(receive(output.fd, &info, sizeof info, &snapshot) &&
          !memcmp(info.tag, "GPU2", 4) && info.session == f.session &&
          info.id == f.id && info.seq == f.seq && bridge.ready.empty(), "late RAW2 fallback");
    auto retry = bridge.leases.front().retire;
    check(bridge.next_ms(t + 36ms) > 0, "release retry spins");
    bridge.expire(retry);
    check(bridge.count == before + 1 && bridge.leases.size() == 2 &&
          bridge.next_ms(retry) > 0, "repeated snapshot or lost pending release");
    drainReplies(replies.fd, filled);
    bridge.expire(bridge.leases.front().retire);
    expectRelease(replies.fd, f.id, f.seq);
    bridge.expire(t + 160ms - 1ns);
    check(bridge.count == before + 1 && bridge.leases.size() == 1 &&
          bridge.leases.front().frame.seq == next.seq, "newest expired early");
    noReply(replies.fd);
    bridge.expire(t + 160ms);
    expectRelease(replies.fd, f.id, next.seq);
    check(bridge.leases.empty() && bridge.ready.size() == 1 &&
          bridge.ready.front().info.seq == next.seq && bridge.count == before + 2,
          "newest snapshot timeout");
    bridge.prune(f.session, f.id, 0);
    noReply(replies.fd);
    std::cerr << "PASS superseded snapshot, late RAW2 fallback, release retry and idle grace\n";
    return snapshot;
}

static void testMod(GPU &source, Broker &bridge, uint64_t mod, unsigned seq) {
    constexpr unsigned w = 128, h = 64, bytes = w * h * 4;
    auto upload = source.buffer(bytes, true);
    auto readback = source.buffer(bytes, true);
    std::vector<uint8_t> pixels(bytes);
    for (unsigned i = 0; i < bytes; i++)
        pixels[i] = uint8_t((i ^ (i / (4 * w)) ^ seq) * 43);
    void *mapped = nullptr;
    VK(vkMapMemory(source.dev, upload->mem, 0, bytes, 0, &mapped));
    memcpy(mapped, pixels.data(), bytes);
    vkUnmapMemory(source.dev, upload->mem);
    // Export a filled image in the same explicit layout a Wayland client provides.
    VkImageDrmFormatModifierListCreateInfoEXT l{
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
    l.drmFormatModifierCount = 1;
    l.pDrmFormatModifiers = &mod;
    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &l};
    ext.handleTypes = DMA;
    auto img = source.image(w, h, BGRA, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            DRM, &ext);
    source.allocate(img, ~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DMA);
    VkImageSubresource sub{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(source.dev, img->img, &sub, &layout);
    source.begin();
    source.imagebar(img->img, VK_IMAGE_LAYOUT_UNDEFINED, DST, 0, WR);
    VkBufferImageCopy region{};
    region.imageSubresource = BASE;
    region.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(source.cmd, upload->buf, img->img, DST, 1, &region);
    source.imagebar(img->img, DST, GENERAL, WR, 0, source.family, FOREIGN);
    source.finish();
    // Direct transfers import the image into the receiver's command buffer.
    {
        auto output =
            bridge.image(w, h, BGRA, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         VK_IMAGE_TILING_OPTIMAL, nullptr);
        bridge.allocate(output, ~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        auto directPixels = bridge.buffer(bytes, true);
        auto directFd = source.exportfd(img, DMA);
        int channel = -1;
        Response r{{'R', 'A', 'W', '2'}, 1, 1,  seq, w, h, uint32_t(layout.offset), uint32_t(layout.rowPitch),
                   DRM_FORMAT_ARGB8888,  0, mod};
        bridge.begin();
        bridge.imagebar(output->img, VK_IMAGE_LAYOUT_UNDEFINED, DST, 0, WR);
        check(directCopy(bridge.dev, vkGetDeviceProcAddr, bridge.cmd, output->img, DST, bridge.family, 0, r,
                         directFd.fd, channel),
              "direct import failed");
        bridge.imagebar(output->img, DST, SRC, WR, RD);
        vkCmdCopyImageToBuffer(bridge.cmd, output->img, SRC, directPixels->buf, 1, &region);
        VK(vkEndCommandBuffer(bridge.cmd));
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount=1;
        submit.pCommandBuffers=&bridge.cmd;
        VkFence caller=(seq&1) ? VK_NULL_HANDLE : bridge.fence;
        VK(portal_submit(bridge.dev, bridge.queue, 1, &submit, caller, vkQueueSubmit));
        portal_cleanup(bridge.dev);
        if(caller)VK(vkWaitForFences(bridge.dev,1,&caller,VK_TRUE,UINT64_MAX));
        VK(vkMapMemory(bridge.dev, directPixels->mem, 0, bytes, 0, &mapped));
        bool correct = !memcmp(mapped, pixels.data(), bytes);
        vkUnmapMemory(bridge.dev, directPixels->mem);
        check(correct, "direct pixel mismatch");
    }
    // The broker imports the DMA-BUF and stages it in an exportable buffer.
    Frame msg{{'D', 'M', 'A', '2'},
              1,
              seq,
              w,
              h,
              DRM_FORMAT_ARGB8888,
              uint32_t(layout.rowPitch),
              uint32_t(layout.offset),
              0,
              1,
              mod,
              1,
              0};
    bridge.validate(msg);
    for (bool rapid : {false,true}) {
        Response info{};
        auto fd = testSnapshot(bridge, msg, source.exportfd(img, DMA), info, rapid);
        auto size = (uint64_t(info.hi) << 32) | info.lo;
        auto out = source.buffer(bytes, false, &fd, info.type, size);
        source.begin();
        source.bufbar(out->buf, 0, RD, EXTERNAL, source.family);
        VkBufferCopy copy{0, 0, bytes};
        vkCmdCopyBuffer(source.cmd, out->buf, readback->buf, 1, &copy);
        source.finish();
        VK(vkMapMemory(source.dev, readback->mem, 0, bytes, 0, &mapped));
        bool match = !memcmp(mapped, pixels.data(), bytes);
        vkUnmapMemory(source.dev, readback->mem);
        check(match, "pixel mismatch");
    }
    std::cerr << "PASS direct and staged, modifier 0x" << std::hex << mod << std::dec << " " << bytes
              << " bytes\n";
}
int main() {
    try {
        GPU source;
        Broker bridge("unused", false);
        testSkipped(bridge);
        testDeadlines(bridge);
        auto producer = apf::portalDevice(source.physical);
        auto consumer = apf::portalDevice(bridge.physical);
        check(producer && consumer && producer->render == consumer->render, "render node mismatch");
        unsigned tests = 0;
        for (auto m : source.modifiers(BGRA)) {
            if (m.drmFormatModifierPlaneCount != 1 ||
                !(m.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
                continue;
            if (!(source.features(BGRA, m.drmFormatModifier,
                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) &
                  VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))
                continue;
            testMod(source, bridge, m.drmFormatModifier, ++tests);
        }
        check(tests > 0, "no testable single plane modifiers");
    } catch (const std::exception &e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
