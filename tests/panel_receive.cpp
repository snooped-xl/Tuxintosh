// SPDX-License-Identifier: GPL-3.0-or-later
// Built and run by panel_receive.sh in an isolated loopback namespace.
#include "PanelLink.h"
#include "panel_link.h"

#include <QCoreApplication>
#include <QTcpServer>
#include <QThread>
#include <QtEndian>
#include <cassert>
#include <cstdio>
#include <sys/socket.h>
#include <unistd.h>

// Only recv references linked into this fixture are wrapped. Qt's own
// buffered reads remain inside its shared library and do not contribute.
static size_t directBytes = 0;
extern "C" ssize_t __real_recv(int, void*, size_t, int);
extern "C" ssize_t __wrap_recv(int fd, void* dst, size_t size, int flags) {
  const ssize_t n = __real_recv(fd, dst, size, flags);
  if (n > 0) directBytes += size_t(n);
  return n;
}

static QByteArray words(std::initializer_list<quint32> values) {
  QByteArray bytes;
  for (auto v : values) {
    v = qToLittleEndian(v);
    bytes.append(reinterpret_cast<const char*>(&v), sizeof v);
  }
  return bytes;
}

static void step() {
  QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
  QThread::msleep(1);
}

int main(int argc, char** argv) {
  alarm(15);
  QCoreApplication app(argc, argv);
  QTcpServer server;
  assert(server.listen(QHostAddress::LocalHost));
  constexpr int w = 1920, h = 1080;
  QByteArray pixels(w*h*4, Qt::Uninitialized);
  for (int i = 0; i < pixels.size(); ++i) pixels[i] = char((i * 13 + i / 1024) % 253);
  const auto left = words({kPanelBgrx, w, h, 11, 0, 0, w, h});
  const auto right = words({kPanelBgrx2, w, h, 12, 0, 0, w, h});
  const auto patch = words({kPanelBgrx2, w, h, 13, w-1, h-1, 1, 1}) + "abcd";

  PanelLink link;
  link.enableNativeFrames(true);
  link.enableSecondDisplay();
  int frames = 0;
  QObject::connect(&link, &PanelLink::frame, [&](const QImage& image, quint32 seq, bool head) {
    assert(head == (frames == 1) && seq == (head ? 12 : 11));
    assert(image.size() == QSize(w, h) && image.format() == QImage::Format_RGB32);
    assert(image.sizeInBytes() == pixels.size());
    assert(!memcmp(image.constBits(), pixels.constData(), pixels.size()));
    ++frames;
  });
  QObject::connect(&link, &PanelLink::patch, [&](QSize size, QRect area, QByteArrayView data, bool head) {
    assert(frames == 2 && head && size == QSize(w, h));
    assert(area == QRect(w-1, h-1, 1, 1) && data == QByteArrayView("abcd"));
    ++frames;
  });
  link.start(server.serverPort());
  const bool shared=qEnvironmentVariableIntValue("TUX_PANEL_SHARED")==1;
  const bool paired=shared && qEnvironmentVariableIntValue("TUX_PANEL_PAIR")==1;
  QImage held[2];
  int borrowed=0;
  QObject::connect(&link,&PanelLink::snapshot,[&](const QImage& image,QRect area,quint32 seq,bool head){
    assert(paired && image.sizeInBytes()==pixels.size());
    assert(image.format()==QImage::Format_RGB32);
    if(seq<20){
      assert(seq==11+unsigned(head) && head==(frames==1));
      assert(area==image.rect() && !memcmp(image.constBits(),pixels.constData(),pixels.size()));
      held[head]=image;
      ++frames;
    }else{
      assert(seq==20+unsigned(head) && head==bool(borrowed));
      assert(area==QRect(1,1,w-2,h-2));
      assert(!memcmp(image.constBits()+4*(w+1),"abcd",4));
      assert(!memcmp(held[head].constBits(),pixels.constData(),pixels.size()));
      ++borrowed;
    }
  });
  panel_ipc::Sender sender;
  bool first=true;
  auto connectPanel = [&] {
    while (!server.hasPendingConnections()) step();
    auto* peer = server.nextPendingConnection();
    peer->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    auto hello = words({kPanelPower, 1, 72, kPanelBgrx});
    assert(peer->write(hello) == hello.size());
    while (peer->bytesAvailable() < 40) step();
    assert(peer->read(20) == words({kPanelBgrx, 1, kPanelBgrx2, 0, 0}));
    if(shared){
      while(peer->bytesAvailable()<40)step();
      const auto offer=peer->read(20);
      assert(offer.first(8)==words({kPanelBgrx,paired ? panel_ipc::pairOffer : panel_ipc::offer}));
      if(first){
        quint32 key[3];
        qFromLittleEndian<quint32>(offer.constData()+8,3,key);
        sender.connectOnce(peer->socketDescriptor(),key,true,paired);
        assert(sender.offered);
      }
    }
    assert(peer->read(20) == words({kPanelBgrx, 0, kPanelRelative, 0, 0}));
    if(shared && first){
      while(peer->bytesAvailable()<20)step();
      assert(peer->read(20)==words({kPanelBgrx,panel_ipc::ready,0,0,0}));
      sender.accept();first=false;
    }
    return peer;
  };
  auto* peer = connectPanel();
  auto send = [&](const QByteArray& data) {
    assert(peer->write(data) == data.size());
    do step(); while (peer->bytesToWrite());
    step();
  };

  // Both control and payload boundaries can fall anywhere. No partial
  // image may be published, including when a second head follows it.
  const bool direct = !qEnvironmentVariableIntValue("TUX_PANEL_BUFFERED");
  if(shared){
    assert(sender.buffer(0) && sender.buffer(1));
    memcpy(sender.buffer(0),pixels.data(),pixels.size());
    memcpy(sender.buffer(1),pixels.data(),pixels.size());
    sender.hold(0,11);sender.hold(1,12);
    const auto full=words({panel_ipc::primary,w,h,11,0,0,w,h});
    send(full.first(25));
    assert(!frames);
    send(full.last(7)+words({panel_ipc::secondary,w,h,12,0,0,w,h}));
    if (paired) {
      while(frames<2)step();
      assert(peer->bytesAvailable()==0);
      for (unsigned head:{0u,1u}) {
        auto* p=sender.buffer(2+head);
        assert(p && !sender.buffer(head));
        memcpy(p,pixels.constData(),pixels.size());
        memcpy(p+4*(w+1),"abcd",4);
        sender.hold(2+head,20+head);
        send(words({head?panel_ipc::secondaryAlt:panel_ipc::primaryAlt,w,h,20+head,1,1,w-2,h-2}));
        while(peer->bytesAvailable()<20)step();
        assert(peer->read(20)==words({kPanelBgrx,panel_ipc::consumed,2+head,20+head,0}));
        sender.release(2+head,20+head);
      }
      assert(borrowed==2 && !sender.buffer(0) && !sender.buffer(1));
      // First write must detach before the sender may reuse the page.
      held[1].bits()[0]^=1;
      assert(held[1].constBits()[0]!=static_cast<unsigned char>(pixels[0]));
      assert(!memcmp(sender.pixels+panel_ipc::capacity,pixels.constData(),pixels.size()));
      while(peer->bytesAvailable()<20)step();
      assert(peer->read(20)==words({kPanelBgrx,panel_ipc::consumed,1,12,0}));
      sender.release(1,12);
    } else {
    while(frames<2 || peer->bytesAvailable()<40)step();
    for(unsigned head : {0u,1u}){
      assert(!sender.buffer(head));
      assert(peer->read(20)==words({kPanelBgrx,panel_ipc::consumed,head,11+head,0}));
      sender.release(head,11+head);
    }
    }
    memcpy(sender.buffer(1)+pixels.size()-4,"abcd",4);
    send(words({panel_ipc::secondary,w,h,13,w-1,h-1,1,1}));
    while(frames<3)step();
    assert(directBytes==0);
  } else {
  send(left.first(7));
  send(left.sliced(7, 24));
  send(left.last(1));
  send(pixels.first(15));
  send(pixels.sliced(15, pixels.size() - 16));
  assert(frames == 0);
  send(pixels.last(1) + right + pixels + patch);
  while (frames < 3) step();
  assert(frames == 3);
  assert((directBytes > 0) == direct);
  }

  // Closing a partial frame must reset the cap, canvas and pending read.
  send(left + pixels.first(32000));
  peer->disconnectFromHost();
  peer = connectPanel();
  if (paired) {
    // The old head survives disconnect. No stale ACK may reach the new peer.
    assert(!memcmp(held[0].constBits(),pixels.constData(),pixels.size()));
    held[0]={};
    step();step();
    assert(peer->bytesAvailable()==0);
  }
  const size_t beforeReconnectFrame = directBytes;
  send(left + pixels);
  while (frames < 4) step();
  assert(frames == 4);
  assert((directBytes > beforeReconnectFrame) == direct);
  // An invalid rectangle after a valid full frame is never consumed.
  if(shared)send(words({panel_ipc::primary,w,h,14,0,0,w,h}));
  else send(words({kPanelBgrx, w, h, 14, w-1, h-1, 2, 1}));
  while (link.connected()) step();
  link.stop();
  assert(frames == 4);
  std::printf("Panel receive passed, direct recv bytes=%zu\n", directBytes);
}
