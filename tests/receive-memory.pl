#!/usr/bin/perl
# SPDX-License-Identifier: GPL-2.0-only
# Receive TCP data while the guest's free memory is fragmented. Run "serve"
# on the Mac and "check" as root in a disposable guest.
use strict;
use warnings;
use Socket;
use POSIX qw(:sys_wait_h);
use IO::Handle;

my ($mode, $host, $port) = @ARGV;
my $bytes = 2 << 20;
sub block { my $id = shift; join '', map { chr(($id + $_ * 17) & 255) } 0 .. 65535 }
sub dial {
    socket(my $s, PF_INET, SOCK_STREAM, getprotobyname('tcp') || 6) or die "socket: $!";
    return $s;
}

if (($mode // '') eq 'serve' && $host) {
    $SIG{CHLD} = 'IGNORE';
    my $s = dial();
    bind($s, sockaddr_in(0, inet_aton($host))) && listen($s, 64) or die "listen: $!";
    $| = 1;
    print "$host ", (sockaddr_in(getsockname($s)))[0], "\n";
    while (1) {
        my $peer = accept(my $c, $s) or next;
        if (inet_ntoa((sockaddr_in($peer))[1]) ne $host || fork()) { close $c; next }
        alarm 60;
        sysread($c, my $id, 1) == 1 or exit 1;
        my $data = block(ord $id);
        for (my $sent = 0; $sent < $bytes;) {
            my $n = syswrite($c, $data, 65536 - $sent % 65536, $sent % 65536) or exit 1;
            $sent += $n;
        }
        exit 0;
    }
} elsif (($mode // '') eq 'check' && $port) {
    my ($streams, $rounds) = (8, 3);
    # Fill memory with a file and free every other page. Then use up the
    # blocks that are still large, so that a full segment finds none.
    my $dir = '/run/receive-memory';
    mkdir $dir;
    open(my $oom, '>', "/proc/$$/oom_score_adj") or die $!;
    print $oom "-1000\n";
    close $oom;
    open(my $min, '>', '/proc/sys/vm/min_free_kbytes') or die $!;
    print $min "2048\n";
    close $min;
    system('mount', '-t', 'tmpfs', '-o', 'size=100%', 'tmpfs', $dir) == 0 or die 'tmpfs';
    open(my $fill, '+>', "$dir/fill") or die $!;
    sub free { open(my $f, '<', '/proc/meminfo'); my %m = map { /^(\w+):\s+(\d+)/ } <$f>; return $m{MemFree} }
    # Free blocks of 128 KiB and more, over all zones
    sub large { open(my $f, '<', '/proc/buddyinfo'); my $n = 0; while (<$f>) { my @c = split; $n += $_ for @c[9 .. $#c] } return $n }
    my $size = 0;
    while (free() > 12 << 10) { syswrite($fill, "\x5a" x (1 << 20)) == 1 << 20 or last; $size += 1 << 20 }
    # fallocate(fd, PUNCH_HOLE | KEEP_SIZE, offset, 4096) on ARM64
    for (my $at = 0; $at < $size; $at += 8192) { syscall(47, fileno($fill), 3, $at + 0, 4096) == 0 or die "punch: $!" }
    my @hold;
    while (large() > 0 && @hold < 1024) {
        socketpair(my $one, my $two, AF_UNIX, SOCK_DGRAM, PF_UNSPEC) or die "socketpair: $!";
        $one->blocking(0);
        1 while syswrite($one, "\0" x 32000);
        push @hold, $one, $two;
    }
    open(my $info, '<', '/proc/buddyinfo'); print <$info>;
    printf "free %d MiB, %d large blocks, %d sockets\n", free() >> 10, large(), scalar @hold;
    for my $round (1 .. $rounds) {
        my @child;
        for my $id (1 .. $streams) {
            my $pid = fork() // die "fork: $!";
            if ($pid) { push @child, $pid; next }
            alarm 60;
            my $s = dial();
            connect($s, sockaddr_in($port, inet_aton($host))) or die "connect: $!";
            syswrite($s, chr $id);
            my ($data, $got) = (block($id), 0);
            while ((my $n = sysread($s, my $in, 65536) // die "read: $!") > 0) {
                for (my $i = 0; $i < $n;) {
                    my $start = $got % 65536;
                    my $m = $n - $i < 65536 - $start ? $n - $i : 65536 - $start;
                    substr($in, $i, $m) eq substr($data, $start, $m) or die "stream $id: wrong data near $got";
                    $i += $m; $got += $m;
                }
            }
            $got == $bytes or die "stream $id: $got bytes";
            exit 0;
        }
        for (@child) { waitpid($_, 0); $? and die "round $round failed" }
        print "round $round ok\n";
    }
    close $fill; unlink "$dir/fill"; system('umount', $dir);
    print "PASS ", $streams * $rounds, " streams with fragmented memory\n";
} else {
    die "Usage: $0 serve ADDRESS | check ADDRESS PORT\n";
}
