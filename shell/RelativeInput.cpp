// SPDX-License-Identifier: GPL-3.0-or-later
#include "RelativeInput.h"
#include <xcb/xinput.h>
#include <sys/un.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstring>
#include <cmath>

// No pointer sampling until F6, current focus and a live client constraint agree.
// A separate XI 2.1 connection means closing it drops the entire subscription.
RelativeInput::RelativeInput(std::function<bool()> allow, std::function<void()> release):allowed_(std::move(allow)),release_(std::move(release)) {
  dir_=qgetenv("TUX_SESSION_DIR");
  struct stat st{};
  if (!dir_.startsWith('/') || lstat(dir_,&st) || !S_ISDIR(st.st_mode) ||
      st.st_uid!=getuid() || (st.st_mode&077)) return;
  sockaddr_un a{}; a.sun_family=AF_UNIX;
  const auto name=dir_+"/capture.sock";
  if (size_t(name.size()+15)>=sizeof a.sun_path) return;
  strcpy(a.sun_path,name);
  fd_=socket(AF_UNIX,SOCK_DGRAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
  int on=1;
  if (fd_<0 || setsockopt(fd_,SOL_SOCKET,SO_PASSCRED,&on,sizeof on) ||
      bind(fd_,reinterpret_cast<sockaddr*>(&a),sizeof a)) return;
  me_=name;
  auto* n=new QSocketNotifier(fd_,QSocketNotifier::Read,this);
  connect(n,&QSocketNotifier::activated,this,[this]{incoming();});
  connect(&timer_,&QTimer::timeout,this,[this]{if (!locked()) cancel();});
}
RelativeInput::~RelativeInput(){
  cancel();
  if (fd_>=0) close(fd_);
  if (!me_.isEmpty()) unlink(me_);
}
void RelativeInput::send(const QByteArray& message) {
  sockaddr_un a{}; a.sun_family=AF_UNIX;
  if (peer_.isEmpty() || size_t(peer_.size())>=sizeof a.sun_path) return;
  strcpy(a.sun_path,peer_);
  sendto(fd_,message,message.size(),MSG_DONTWAIT|MSG_NOSIGNAL,reinterpret_cast<sockaddr*>(&a),sizeof a);
}
void RelativeInput::cancel() {
  timer_.stop();
  if (events_) {events_->setEnabled(false);events_->deleteLater();events_=nullptr;}
  if (x_) {xcb_disconnect(x_);x_=nullptr;}
  if (!peer_.isEmpty()) send("CANCEL "+surface_);
  peer_.clear(); surface_.clear();
}
bool RelativeInput::begin() {
  int screen=0; x_=xcb_connect(nullptr,&screen);
  if (!x_ || xcb_connection_has_error(x_)) return false;
  auto* ext=xcb_get_extension_data(x_,&xcb_input_id);
  if (!ext || !ext->present) return false;
  opcode_=ext->major_opcode;
  auto* ver=xcb_input_xi_query_version_reply(x_,xcb_input_xi_query_version(x_,2,1),nullptr);
  const bool ok=ver && (ver->major_version>2 || (ver->major_version==2 && ver->minor_version>=1));
  free(ver);
  if (!ok) return false;
  auto it=xcb_setup_roots_iterator(xcb_get_setup(x_));
  while (it.rem && screen-->0) xcb_screen_next(&it);
  if (!it.rem) return false;
  struct {xcb_input_event_mask_t head; uint32_t mask;} m{
      {XCB_INPUT_DEVICE_ALL_MASTER,1},XCB_INPUT_XI_EVENT_MASK_RAW_MOTION};
  auto* err=xcb_request_check(x_,xcb_input_xi_select_events_checked(x_,it.data->root,1,&m.head));
  if (err) {free(err);return false;}
  events_=new QSocketNotifier(xcb_get_file_descriptor(x_),QSocketNotifier::Read,this);
  connect(events_,&QSocketNotifier::activated,this,[this]{motion();});
  timer_.start(100);
  return true;
}
void RelativeInput::incoming() {
  for(int count=0;count<64;++count) {
    char buf[128]{};
    alignas(cmsghdr) char ancillary[CMSG_SPACE(sizeof(ucred))]{};
    sockaddr_un a{};
    iovec io{buf,sizeof buf};
    msghdr msg{&a,sizeof a,&io,1,ancillary,sizeof ancillary,0};
    auto n=recvmsg(fd_,&msg,MSG_DONTWAIT);
    if (n<0) break;
    auto* h=CMSG_FIRSTHDR(&msg);
    if (!h || h->cmsg_level!=SOL_SOCKET || h->cmsg_type!=SCM_CREDENTIALS ||
        (msg.msg_flags&(MSG_TRUNC|MSG_CTRUNC))) continue;
    ucred credential{};memcpy(&credential,CMSG_DATA(h),sizeof credential);
    if (credential.uid==getuid() && QByteArray(buf,n)=="RELEASE") {
      if (allowed_()) release_();
      continue;
    }
    auto parts=QByteArray(buf,n).trimmed().split(' ');
    if (credential.uid!=getuid() || parts.size()!=3 ||
        parts[1]!=QByteArray::number(credential.pid) || !parts[2].toUInt()) continue;
    auto peer=dir_+"/pointer-"+parts[1]+".sock";
    if (peer!=QByteArray(a.sun_path,strnlen(a.sun_path,sizeof a.sun_path))) continue;
    if (parts[0]=="UNLOCK") {
      if (peer==peer_ && surface_==parts[2]) cancel();
    } else if (parts[0]=="LOCK" && allowed_()) {
      if (peer_!=peer || surface_!=parts[2]) {
        cancel();peer_=peer;surface_=parts[2];
        if (!begin()) {cancel();continue;}
      }
      age_.start();
      send("ACTIVE "+surface_);
    }
  }
}
void RelativeInput::motion() {
  if (!locked() || xcb_connection_has_error(x_)) {cancel();return;}
  while (auto* e=xcb_poll_for_event(x_)) {
    if ((e->response_type&127)==XCB_GE_GENERIC) {
      auto* m=reinterpret_cast<xcb_input_raw_motion_event_t*>(e);
      if (m->extension==opcode_ && m->event_type==XCB_INPUT_RAW_MOTION && m->valuators_len) {
        auto mask=xcb_input_raw_button_press_valuator_mask(m)[0];
        const auto* v=xcb_input_raw_button_press_axisvalues_raw(m);
        auto read=[&](){double r=v->integral+std::ldexp(double(v->frac),-32);++v;return r;};
        double dx=(mask&1)?read():0,dy=(mask&2)?read():0;
        if (dx||dy) send("REL "+surface_+' '+QByteArray::number(dx,'g',12)+' '+QByteArray::number(dy,'g',12));
      }
    }
    free(e);
  }
}
