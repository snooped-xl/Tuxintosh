# SPDX-License-Identifier: GPL-3.0-or-later
# Token counts of network agents. Run with the guest's /usr/bin/perl in a private Tuxintosh root.
use strict; use Socket; $|=1; my $bad=0;
sub ok { my($n,$c)=@_; print(($c?"ok   ":"FAIL "),$n,"\n"); $bad++ unless $c }
sub ctl { my($name)=@_; socket(my $s,32,2,2) or die "socket $!"; my $i=pack("La96",0,$name); ioctl($s,0xc0644e03,$i) or die "ioctl $!";
  my $id=unpack("L",$i); connect($s,pack("CCSLLL5",32,32,2,$id,0,(0)x5)) or die "connect $!"; return ($s,$id) }
# perl's getsockopt has a fixed 256-byte buffer; call the system call itself for exact lengths.
sub get { my($s,$opt,$buf)=@_; my $len=pack("L",length $buf); my $r=syscall(118,fileno($s),2,$opt,$buf,$len); return $r==-1 ? "errno ".($!+0) : $buf }
sub cnt { my $b=get($_[0],23,pack("L",0xa5a5a5a5)); length($b)==4 ? unpack("L",$b) : $b }
my($s,$id)=ctl("com.apple.net.netagent"); print "control id $id\n";
ok("new agent has 0 tokens", cnt($s) eq "0");
ok("add token", setsockopt($s,2,21,"T"x48)) for 1..4;
ok("4 tokens counted (got ".cnt($s).")", cnt($s) eq "4");
open(my $d,"+<&",$s) or die; ok("a duplicate sees them (got ".cnt($d).")", cnt($d) eq "4");
my $pid=fork; if(!$pid){ setsockopt($d,2,21,"child"); exit(cnt($d) eq "5" ? 0:1) } waitpid $pid,0;
ok("a child process shares the count", $?==0 && cnt($s) eq "5");
$pid=fork; if(!$pid){ use Fcntl; fcntl($d,F_SETFD,0); exec "/usr/bin/perl","-e",'my $b=pack("L",9);my $l=pack("L",4);syscall(118,$ARGV[0]+0,2,23,$b,$l);exit(unpack("L",$b)==5?0:1)',fileno($d) } waitpid $pid,0;
ok("also after exec", $?==0);
close $s; ok("it survives closing the first descriptor", cnt($d) eq "5");
ok("wrong length is refused", get($d,23,"x"x8) eq "errno 22");
ok("flush", setsockopt($d,2,22,"") && cnt($d) eq "0");
my($m)=ctl("com.apple.net.netagent"); ok("session mode", setsockopt($m,2,28,pack("L",1)));
my($a,$b)=("A"x16,"B"x16); setsockopt($m,2,21,$a."tok") for 1..2; setsockopt($m,2,21,$b."tok");
ok("each agent has its own count", get($m,23,$a.pack("L",9)) eq $a.pack("L",2) && get($m,23,$b.pack("L",9)) eq $b.pack("L",1));
my($o,$oid)=ctl("com.apple.net.utun_control"); ok("other controls answer as before (id $oid)", $oid==1 && setsockopt($o,2,21,"x") && cnt($o) eq "0");
my($n,$nid)=ctl("com.apple.network.statistics"); ok("statistics control keeps id 2", $nid==2);
print $bad ? "RESULT: $bad failed\n" : "RESULT: all passed\n"; exit($bad?1:0);
