#!/usr/bin/perl
# Sends one ffmpeg job (its arguments, NUL-separated) to the job server and relays the job's stderr back, so that
# Jellyfin sees an ordinary ffmpeg run. Jellyfin stops a job by writing "q" to stdin or by a signal; either one
# closes the connection, and the server then stops the job. If the server doesn't answer within 2 s, the job runs
# here. Usage: ffmpeg-remote.pl REAL_FFMPEG HOST:PORT ffmpeg-args...
use strict; use warnings; use IO::Socket::INET; use IO::Select;
my ($real, $remote, @args) = @ARGV;
my $s = IO::Socket::INET->new(PeerAddr => $remote, Proto => 'tcp', Timeout => 2);
unless ($s) {
    print STDERR "ffmpeg-proxy: job server $remote unreachable ($!), running locally\n";
    exec($real, @args) or die "exec $real: $!";
}
$SIG{TERM} = $SIG{INT} = sub { close($s); exit 255 };
my $body = join("\0", @args);
print $s "POST /run HTTP/1.0\r\nContent-Length: " . length($body) . "\r\n\r\n" . $body;
my $sel = IO::Select->new($s, \*STDIN);
my ($hdr, $buf, $rc) = (1, '', 1);
$| = 1; select(STDERR); $| = 1;
LOOP: while (1) {
    for my $fh ($sel->can_read(1)) {
        if ($fh == \*STDIN) {
            my $n = sysread(STDIN, my $in, 64);
            if (!$n) { $sel->remove(\*STDIN); next; }
            if ($in =~ /q/) { close($s); exit 255 }
            next;
        }
        my $n = sysread($s, my $chunk, 8192);
        last LOOP unless $n;
        $buf .= $chunk;
        if ($hdr) { my $p = index($buf, "\r\n\r\n"); next if $p < 0; $buf = substr($buf, $p + 4); $hdr = 0; }
        while ((my $p = index($buf, "\n")) >= 0) {
            my $line = substr($buf, 0, $p + 1); $buf = substr($buf, $p + 1);
            if ($line =~ /^__EXIT__ (-?\d+)/) { $rc = $1; next; }
            print STDERR $line;
        }
    }
}
print STDERR $buf if length $buf;
exit($rc < 0 ? 255 : $rc);
