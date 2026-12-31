// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic Linux transport check. No real panel, display or guest.
#include "../link/panel_shared.h"
#include "../kernel/panel_damage.h"
#include "../kernel/panel_transport.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <netinet/tcp.h>
#include <sys/random.h>
#include <thread>
#include <algorithm>
#include <type_traits>
#include <dirent.h>

using namespace panel_ipc;
using namespace idroid::hostlink;
struct Local {
  FD client, server;
  Local() {
    FD listener;
    listener.reset(socket(AF_INET, SOCK_STREAM|SOCK_CLOEXEC, 0));
    assert(listener.value>=0);
    sockaddr_in a{};
    a.sin_family=AF_INET;
    a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    auto* addr=reinterpret_cast<sockaddr*>(&a);
    socklen_t len=sizeof a;
    assert(!bind(listener.value,addr,len) && !listen(listener.value,1));
    assert(!getsockname(listener.value,addr,&len));
    client.reset(socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0));
    assert(!connect(client.value,addr,len));
    server.reset(accept4(listener.value,nullptr,nullptr,SOCK_CLOEXEC));
    assert(local(server.value));
    int on=1;
    timeval timeout{3,0};
    for (int fd : {client.value,server.value}) {
      assert(!setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&on,sizeof on));
      assert(!setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof timeout));
      assert(!setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof timeout));
    }
  }
};
static size_t openFds() {
  DIR* d=opendir("/proc/self/fd");
  assert(d);
  size_t n=0;
  while (readdir(d)) ++n;
  closedir(d);
  return n;
}
static void keygen(uint32_t (&key)[3]) {assert(getrandom(key,sizeof key,0)==sizeof key);}
static void handshake(Local& tcp,Sender& s,Receiver& r,bool dual) {
  uint32_t key[3];
  keygen(key);
  assert(r.start(key,dual));
  assert(!r.receive());
  s.accept();
  assert(!s.buffer(0));
  s.connectOnce(tcp.server.value,key,dual);
  assert(!s.buffer(0) && r.receive());
  assert(r.pixels && !s.buffer(0));
  assert(r.size==capacity*(dual?2:1));
  assert(r.listener.value<0 && r.peer.value<0);
  assert(!r.receive());
  s.accept();
  assert(s.buffer(0)!=nullptr);
  assert(dual==(s.buffer(1)!=nullptr));
  assert(!s.buffer(2) && !s.buffer(UINT32_MAX));
  s.hold(2, 0);
  s.hold(UINT32_MAX, UINT32_MAX);
  s.release(UINT32_MAX, 0);
  assert(s.buffer(0) && dual == (s.buffer(1) != nullptr));
  if (dual) assert(s.buffer(1)==s.buffer(0)+capacity);
  // A read-only mapping from a FUTURE_WRITE sealed memfd cannot be
  // upgraded, even while the sender is actively writing its original map.
  assert(mprotect(r.pixels,r.size,PROT_READ|PROT_WRITE)==-1 && (errno==EACCES||errno==EPERM));
}
static void checkPair(bool dual) {
  Local tcp;
  Sender s;
  Receiver r;
  uint32_t key[3];
  keygen(key);
  assert(r.start(key,dual,true));
  s.connectOnce(tcp.server.value,key,dual,true);
  assert(r.receive() && !s.buffer(0));
  s.accept();
  const unsigned heads=dual?2:1;
  assert(r.size==capacity*2*heads);
  for(unsigned head=0;head<heads;++head) {
    auto* a=s.buffer(head);
    auto* b=s.buffer(2+head);
    assert(a && b==a+capacity*heads);
    PanelDamage d;
    constexpr unsigned pitch=24, height=8;
    uint8_t bytes[pitch*height]={};
    Picture p{bytes,5,height,pitch,false};
    assert(d.capture(p,a,capacity));
    s.hold(head,UINT32_MAX);
    bytes[3*pitch+8]=0xd1;
    assert(d.capture(p,b,capacity) && d.isExternal());
    assert(d.x==2 && d.y==3 && d.width==1 && d.height==1);
    assert(!a[68] && b[68]==0xd1);
    s.hold(2+head,0);
    s.release(head,0);
    assert(!s.buffer(head) && !s.buffer(2+head));
    bytes[2*pitch]=0x23;
    assert(d.capture(p) && !d.isExternal());
    assert(!a[40] && !b[40]);
    s.release(head,UINT32_MAX);
    assert(s.buffer(head)==a && !s.buffer(2+head));
    bytes[1]=0x56;
    assert(d.capture(p,a,capacity));
    assert(a[1]==0x56 && a[40]==0x23 && a[68]==0xd1 && !b[1]);
    s.release(2+head,0);
    assert(s.buffer(2+head)==b);
  }
  if(!dual)assert(!s.buffer(1) && !s.buffer(3));
  assert(!s.buffer(4));
}
static void checkHeads() {
  Local tcp;
  Sender s;
  Receiver r;
  handshake(tcp,s,r,true);
  PanelDamage d[2];
  std::vector<uint8_t> v[2]={{},{}},scratch;
  constexpr size_t w=72,h=15,pitch=w*4+33;
  for(unsigned head=0;head<2;head++) {
    v[head].resize(pitch*h,uint8_t(head+1));
    const auto* read=r.pixels+capacity*head;
    auto* write=s.buffer(head);
    Picture p{v[head].data(),w,h,pitch,false};
    assert(d[head].capture(p,write,capacity) && d[head].isExternal());
    const uint32_t seq=head?UINT32_MAX:0;
    s.hold(head,seq);
    assert(!s.buffer(head));
    s.release(head,seq+1);
    s.release(99,seq);
    assert(!s.buffer(head));
    assert(read[0]==head+1 && read[w*h*4-1]==head+1);
    if(!head)assert(s.buffer(1));
  }
  assert(!s.buffer(0) && !s.buffer(1));
  s.release(0,UINT32_MAX);
  s.release(1,0);
  assert(!s.buffer(0) && !s.buffer(1));
  for (unsigned head:{1u,0u}) {
    const auto* read=r.pixels+capacity*head;
    auto& a=v[head];
    auto& damage=d[head];
    Picture p{a.data(),w,h,pitch,false};
    a[6]=0xfa;
    assert(damage.capture(p,s.buffer(head),capacity) && !damage.isExternal());
    assert(damage.rows(scratch).pixels[2]==0xfa && read[6]==head+1);
    const uint32_t seq=head?UINT32_MAX:0;
    s.release(head,seq);
    assert(s.buffer(head));
    if(head)assert(!s.buffer(0));
    for(unsigned y=1;y<h;y++)a[y*pitch+13]=0xb4;
    assert(damage.capture(p,s.buffer(head),capacity) && damage.isExternal());
    s.hold(head,seq+1);
    s.release(head,seq);
    assert(!s.buffer(head));
    auto rows=damage.rows(scratch);
    assert(rows.stride==4*w && rows.pixels==s.pixels+capacity*head+4*w+12);
    assert(damage.x==3 && damage.width==1 && damage.y==1 && damage.height==h-1);
    for(unsigned y=0;y<h;y++)assert(!memcmp(a.data()+y*pitch,read+y*4*w,4*w));
    s.release(head,seq+1);
    assert(s.buffer(head));
  }
}
static void checkReconnect() {
  Receiver r;
  for (int i=0;i<8;i++) {
    Local tcp;
    {
      Sender s;
      handshake(tcp,s,r,i%2);
      assert(r.pixels[0]==0);
      s.buffer(0)[0]=uint8_t(i+1);
      s.hold(0,89);
      assert(!s.buffer(0));
      if(i%2) {
        r.reset();
        assert(!r.pixels && !r.size);
        assert(!s.buffer(0));
      }
    }
    assert(Sender::active==0);
    if(!(i%2))assert(r.pixels[0]==i+1);
  }
  Local tcp;
  Sender s1,s2,s3;
  Receiver r1,r2,r3;
  handshake(tcp,s1,r1,false);
  handshake(tcp,s2,r2,false);
  uint32_t key[3];keygen(key);
  assert(r3.start(key,false));
  s3.connectOnce(tcp.server.value,key,false);
  assert(!r3.receive());
  s3.accept();
  assert(!s3.buffer(0) && Sender::active==2);
}
static void invalidSetup() {
  Local tcp;
  uint32_t key[3];keygen(key);
  Receiver r;
  Sender s;
  s.connectOnce(-1,key,false);
  assert(!s.attempted);
  assert(r.start(key,false));
  s.connectOnce(tcp.server.value,key,true);
  assert(!r.receive() && !r.pixels);
  assert(r.listener.value<0 && r.peer.value<0);
  assert(!s.buffer(0));
}
static void checkDescriptor(int flags, size_t count, bool accepted) {
  Receiver r;
  uint32_t key[3];
  keygen(key);
  assert(r.start(key,false));
  FD handle,sock;
  sock.reset(socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0));
  sockaddr_un sa{};
  const auto len=address(sa,key);
  assert(!connect(sock.value,reinterpret_cast<sockaddr*>(&sa),len));
  assert(!r.receive() && r.peer.value>=0);
  handle.reset(int(syscall(SYS_memfd_create,"panel-test",3)));
  assert(handle.value>=0 && !ftruncate(handle.value,capacity));
  if (flags) assert(!fcntl(handle.value, F_ADD_SEALS, flags));
  // Identical length and user credentials. Exercise missing and stricter
  // seals and malformed or truncated ancillary data.
  char tag=1;
  iovec vec{&tag,1};
  alignas(cmsghdr) char ctl[CMSG_SPACE(3 * sizeof(int))]{};
  assert(count && count <= 3);
  msghdr m{};
  m.msg_control=ctl;
  m.msg_controllen=CMSG_SPACE(count * sizeof(int));
  m.msg_iov=&vec;
  m.msg_iovlen=1;
  auto* c=CMSG_FIRSTHDR(&m);
  c->cmsg_level=SOL_SOCKET;
  c->cmsg_type=SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(count * sizeof(int));
  for (size_t i = 0; i < count; ++i)
    memcpy(CMSG_DATA(c) + i * sizeof(int), &handle.value, sizeof(int));
  assert(sendmsg(sock.value,&m,MSG_NOSIGNAL)==1);
  assert(r.receive() == accepted && bool(r.pixels) == accepted);
  assert(r.listener.value<0 && r.peer.value<0);
}
static void dimensions() {
  Local tcp;
  Sender s;
  Receiver r;
  handshake(tcp,s,r,false);
  PanelDamage d;
  std::vector<uint8_t> src(capacity+4,0x33);
  Picture p{src.data(),3840,2160,3840*4,false};
  assert(d.capture(p,s.buffer(0),capacity) && d.isExternal());
  assert(!memcmp(r.pixels,src.data(),capacity));
  // One extra pixel, no resizing permitted, use IDBX.
  p.width=uint32_t(capacity/4+1);p.height=1;p.bytes_per_row=capacity+4;
  assert(d.capture(p,s.buffer(0),capacity) && !d.isExternal());
  assert(!memcmp(r.pixels,src.data(),capacity));
}
static void check() {
  auto before=openFds();
  checkPair(true);
  checkPair(false);
  checkHeads();
  checkReconnect();
  invalidSetup();
  checkDescriptor(0, 1, false);
  checkDescriptor(seals & ~F_SEAL_SHRINK, 1, false);
  checkDescriptor(seals | F_SEAL_WRITE, 1, true);
  checkDescriptor(seals, 2, false);
  checkDescriptor(seals, 3, false);
  dimensions();
  assert(openFds()==before && Sender::active==0);
  puts("PASS dual heads, sealed read-only map, stale/wrong ACK, sequence wrap, fallback, size, reconnect, active limit and fd cleanup");
  static_assert(!std::is_copy_constructible_v<FD> && !std::is_copy_assignable_v<FD>);
  static_assert(!std::is_copy_constructible_v<Receiver> && !std::is_copy_assignable_v<Receiver>);
  static_assert(!std::is_copy_constructible_v<Sender> && !std::is_copy_assignable_v<Sender>);
}
static void gpuChannels(bool dual) {
  Local tcp;
  Receiver rx;
  Sender tx;
  uint32_t key[3];
  keygen(key);
  assert(rx.start(key,dual,true));
  rx.retainPeer=true;
  tx.connectOnce(tcp.server.value,key,dual,true,true);
  assert(rx.receive() && rx.peer.value>=0 && tx.peer.value>=0);
  assert(rx.listener.value<0 && (fcntl(rx.peer.value,F_GETFL)&O_NONBLOCK));
  assert(fcntl(tx.peer.value,F_GETFL)&O_NONBLOCK);
  FD fd;
  fd.reset(int(syscall(SYS_memfd_create, "panel-synthetic-gpu",3)));
  assert(fd.value>=0);
  auto bytes=capacity+256;
  assert(ftruncate(fd.value,bytes)==0);
  const uint32_t word=0x9eca606e;
  assert(pwrite(fd.value,&word,4,256)==4);
  const GpuInfo a{0, UINT32_MAX,bytes,256,1},b{2,0,bytes,256,2};
  assert(!tx.sendGpu(a,fd.value));
  GpuInfo info{};
  assert(rx.receiveGpu(info)==-1 && !info.valid());
  tx.accept();
  tx.hold(a.slot,a.seq);
  assert(tx.sendGpu(a,fd.value));
  assert(tx.sendGpu(b,fd.value));
  assert(!tx.sendGpu(a,fd.value) && !tx.sendGpu(b,fd.value));
  assert(!tx.buffer(0) && tx.buffer(2));
  assert(!tx.releaseGpu(UINT32_MAX,0) && !tx.releaseGpu(0,0) && !tx.releaseGpu(2,UINT32_MAX));
  for (auto wanted:{a,b}) {
    FD owned;
    owned.reset(rx.receiveGpu(info));
    assert(info.valid() && !memcmp(&wanted,&info,sizeof info));
    assert(owned.value>=0 && (fcntl(owned.value,F_GETFD)&FD_CLOEXEC));
    uint32_t actual{};
    assert(pread(owned.value,&actual,4,info.offset)==4 && actual==word);
    assert(tx.releaseGpu(info.slot,info.seq));
    assert(!tx.releaseGpu(info.slot,info.seq));
  }
  assert(!tx.buffer(0));
  tx.release(0,a.seq);
  assert(tx.buffer(0));
  assert(!tx.sendGpu(a,-1));
  assert(rx.receiveGpu(info)==-1);
  auto malformed = [&](GpuInfo bad, size_t count = 1, ptrdiff_t length = 0) {
    auto before=openFds();
    char data[sizeof(GpuInfo)+4]{};
    memcpy(data,&bad,sizeof bad);
    iovec iov{data,sizeof data - 4 + length};
    alignas(cmsghdr) char ctl[CMSG_SPACE(3*sizeof(int))]{};
    msghdr m{};
    m.msg_iov=&iov;m.msg_iovlen=1;
    if(count){
      m.msg_control=ctl;
      m.msg_controllen=CMSG_SPACE(count*sizeof(int));
      auto* c=CMSG_FIRSTHDR(&m);
      c->cmsg_level=SOL_SOCKET;c->cmsg_type=SCM_RIGHTS;
      c->cmsg_len=CMSG_LEN(count*sizeof(int));
      for(size_t i=0;i<count;++i)memcpy(CMSG_DATA(c)+i*sizeof(int),&fd.value,sizeof fd.value);
    }
    assert(sendmsg(tx.peer.value,&m,MSG_NOSIGNAL)==ssize_t(iov.iov_len));
    assert(rx.receiveGpu(info)==-1 && openFds()==before);
  };
  malformed(a,0);malformed(a,2);malformed(a,3);malformed(a,1,-1);malformed(a,1,1);
  auto bad=a;
  bad.slot=1;malformed(bad);
  bad=a;bad.size=1920*1080*4-1;malformed(bad);
  bad=a;bad.size=128*1024*1024+1;malformed(bad);
  bad=a;bad.offset=255;malformed(bad);
  bad=a;bad.offset=UINT64_MAX-3;malformed(bad);
  bad=a;bad.serial=0;malformed(bad);
  // Higher-resolution frame (2560x1440) accepted with matching dimensions and rejected if undersized.
  const uint64_t qhdBytes = uint64_t(2560) * 1440 * 4;
  const GpuInfo qhd{0, 7, qhdBytes + 256, 256, 3};
  assert(qhd.valid(2560, 1440) && !GpuInfo{0, 7, qhdBytes - 4, 0, 3}.valid(2560, 1440));
  assert(tx.sendGpu(qhd, fd.value, 2560, 1440));
  FD qhdFd;
  qhdFd.reset(rx.receiveGpu(info, 2560, 1440));
  assert(qhdFd.value >= 0 && info.valid(2560, 1440) && info.seq == 7);
  assert(tx.releaseGpu(0, 7));
  assert(tx.sendGpu(a,fd.value));
  rx.reset();
  assert(!rx.retainPeer && rx.peer.value<0 && !tx.sendGpu(b,fd.value));
}
int main() {
  check();
  auto before=openFds();
  gpuChannels(false);gpuChannels(true);
  assert(openFds()==before && Sender::active==0);
  puts("PASS paired CPU/GPU transport, CLOEXEC, metadata bounds and overflow, independent slots, duplicate/wrong ACK, wrap, malformed/truncated records, queued FD teardown and no leaks");
}
