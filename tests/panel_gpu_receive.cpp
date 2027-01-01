// SPDX-License-Identifier: GPL-3.0-or-later
// CPU-only test of the TMS5 producer/consumer handshake and lease lifetime.
#include "PanelLink.h"
#include <QCoreApplication>
#include <QTcpServer>
#include <QThread>
#include <QtEndian>
#include <cassert>
#include <cstdio>
static QByteArray words(std::initializer_list<quint32> values) {
  QByteArray bytes;
  for (auto v : values) {
    v = qToLittleEndian(v);
    bytes.append(reinterpret_cast<const char*>(&v), sizeof v);
  }
  return bytes;
}
void step() { QCoreApplication::processEvents(QEventLoop::AllEvents, 2); QThread::msleep(1); }
int main(int argc, char** argv) {
  alarm(15);
  QCoreApplication app(argc, argv);
  QTcpServer server;
  assert(server.listen(QHostAddress::LocalHost));
  constexpr int w=2560, h=1440;
  PanelLink link;
  link.enableNativeFrames(true);
  link.start(server.serverPort());
  std::shared_ptr<PanelGpuFrame> lease[2];
  int got=0, baseline=0;
  QObject::connect(&link,&PanelLink::snapshot,[&](const QImage& image,QRect rect,quint32 sequence,bool second) {
    assert(!second && image.size()==QSize(w,h) && rect==image.rect() && sequence==1);
    ++baseline;
  });
  QObject::connect(&link,&PanelLink::gpuFrame,[&](const std::shared_ptr<PanelGpuFrame>& f) {
    assert(f->fd.value>=0 && f->info.valid(w,h) && f->width==w && f->height==h && f->owner);
    assert(fcntl(f->fd.value,F_GETFD)&FD_CLOEXEC);
    int slot=f->info.slot/2;
    assert(!lease[slot]);
    f->accepted=true;
    lease[slot]=f;
    ++got;
  });
  QTcpSocket* peer=nullptr;
  auto send=[&](QByteArray data){assert(peer->write(data)==data.size());do step();while(peer->bytesToWrite());step();};
  auto reply=[&](){while(peer->bytesAvailable()<20)step();return peer->read(20);};
  auto open=[&](panel_ipc::Sender& s) {
    while(!server.hasPendingConnections())step();
    peer=server.nextPendingConnection();
    peer->setSocketOption(QAbstractSocket::LowDelayOption,1);
    send(words({kPanelPower,1,72,kPanelBgrx}));
    assert(reply()==words({kPanelBgrx,1,0,0,0}));
    auto hello=reply();
    assert(hello.first(8)==words({kPanelBgrx,panel_ipc::gpuOffer}));
    quint32 key[3];qFromLittleEndian<quint32>(hello.constData()+8,3,key);
    s.connectOnce(peer->socketDescriptor(),key,false,true,true);
    assert(s.offered);
    assert(reply()==words({kPanelBgrx,0,kPanelRelative,0,0}));
    assert(reply()==words({kPanelBgrx,panel_ipc::ready,0,0,0}));
    s.accept();
    send(words({panel_ipc::primary,w,h,1,0,0,w,h}));
    assert(reply()==words({kPanelBgrx,panel_ipc::consumed,0,1,0}));
  };
  panel_ipc::FD dummy;dummy.reset(memfd_create("test",MFD_CLOEXEC));assert(dummy.value>=0);
  auto picture=[&](panel_ipc::Sender& s,quint32 slot,quint32 sequence) {
    int before=got;
    assert(s.sendGpu({slot,sequence,uint64_t(w)*h*4+4,4,0x1'0000'0002},dummy.value,w,h));
    auto header=words({panel_ipc::gpuFrame,w,h,sequence});
    send(header.first(15));
    assert(got==before);
    send(header.last(1));
    while(got==before)step();
    assert(got==before+1 && peer->bytesAvailable()==0);
  };
  panel_ipc::Sender a,b;
  open(a);
  picture(a,0,0xffffffff);
  picture(a,2,0);
  assert(!a.releaseGpu(0,0));
  int old=lease[1]->fd.value;
  lease[1].reset();
  assert(reply()==words({kPanelBgrx,panel_ipc::gpuRelease,2,0,0}));
  assert(fcntl(old,F_GETFD)==-1 && errno==EBADF);
  assert(a.releaseGpu(2,0));
  auto lost=std::move(lease[0]);
  peer->disconnectFromHost();
  open(b);
  picture(b,0,0xffffffff);
  lost.reset();
  step();step();
  assert(!peer->bytesAvailable());
  lease[0].reset();
  assert(reply()==words({kPanelBgrx,panel_ipc::gpuRelease,0,0xffffffff,0}));
  assert(b.releaseGpu(0,0xffffffff));
  // No CPU patch can be accepted without a new full picture.
  send(words({panel_ipc::primary,w,h,2,0,0,1,1}));
  while(link.connected())step();
  link.stop();
  assert(got==3 && baseline==2);
  {
    auto owner=std::make_shared<PanelMapping>();
    owner->gpuHeld[0]=true;
    bool released=false, failed=true;
    QObject::connect(owner.get(),&PanelMapping::gpuReleased,
      [&](quint32 slot,quint32 seq,bool fail){released=slot==0 && seq==7 && !fail;failed=fail;});
    auto skipped=std::make_shared<PanelGpuFrame>();
    skipped->owner=owner;skipped->info.slot=0;skipped->info.seq=7;skipped->skipped=true;
    skipped.reset();
    assert(released && !failed && !owner->gpuDisabled && !owner->gpuHeld[0]);
  }
  puts("PASS TMS5 partial headers, slot guards, wrapped IDs, descriptor close, reconnect, stale release, skipped frame release and stale CPU patch rejection");
}
