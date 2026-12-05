#!/usr/bin/perl
# Sends one HLS ffmpeg job (its arguments, NUL-separated) to the job server (mac-offload/macff.py) and plays back what
# comes back, so that Jellyfin sees an ordinary ffmpeg run: ffmpeg's stderr goes to stderr, and the HLS files
# ("__FILE__ <name> <size>" and the bytes) are written into the folder of the job's playlist, each as <name>.part
# renamed when complete. Usage: ffmpeg-remote.pl REAL_FFMPEG HOST:PORT ffmpeg-args...
#
# - The job runs here instead if the server doesn't connect within 2 s or doesn't accept the job within 6 s (it
#   refuses one whose input it can't read).
# - Jellyfin stops a job by writing "q" and killing it 5 s later. On "q" the request side of the connection is
#   closed; the server stops ffmpeg as "q" would (it finishes the segment it's writing), and this script exits when it
#   has, so the next job starts after this one is over, as with a local ffmpeg.
# - A kill or a lost connection stops the remote job at once.
use strict; use warnings; use IO::Socket::INET; use IO::Select; use Socket qw(SHUT_WR); use File::Basename qw(dirname);
my ($real, $remote, @args) = @ARGV;
sub local_run { print STDERR "ffmpeg-proxy: $_[0], running locally\n"; exec($real, @args) or die "exec $real: $!"; }

# the folder the files go to: the playlist's (the last argument), else the segments'
my $dir;
$dir = dirname($args[-1]) if @args && $args[-1] =~ /\.m3u8$/;
for my $i (0 .. $#args - 1) { $dir //= dirname($args[$i + 1]) if $args[$i] eq '-hls_segment_filename'; }
local_run("no output folder found") unless defined $dir && -d $dir;

$SIG{PIPE} = 'IGNORE';
my $s = IO::Socket::INET->new(PeerAddr => $remote, Proto => 'tcp', Timeout => 2);
local_run("job server $remote unreachable ($!)") unless $s && $s->peername;
my $body = join("\0", @args);
my $req = "POST /run HTTP/1.0\r\nContent-Length: " . length($body) . "\r\n\r\n" . $body;
while (length $req) {
    my $n = syswrite($s, $req);
    local_run("job server $remote unreachable ($!)") unless $n;
    substr($req, 0, $n) = '';
}
$SIG{TERM} = $SIG{INT} = sub { close($s); exit 255 };

# the status line and headers
my $sel = IO::Select->new($s);
my ($buf, $t0) = ('', time);
while (index($buf, "\r\n\r\n") < 0) {
    if (time - $t0 > 6) { close($s); local_run("job server $remote didn't accept the job within 6 s"); }
    next unless $sel->can_read(1);
    my $n = sysread($s, my $chunk, 65536);
    local_run("job server $remote closed the connection") unless $n;
    $buf .= $chunk;
}
my $p = index($buf, "\r\n\r\n");
my ($status) = substr($buf, 0, $p) =~ m{^HTTP/\S+ (\d+)};
if (!$status || $status != 200) {
    while ($sel->can_read(1)) { my $n = sysread($s, my $more, 4096); last unless $n; $buf .= $more; }
    my ($why) = substr($buf, $p + 4) =~ /^(.{0,200})/s;
    close($s); local_run("job server $remote refused the job (" . ($status // '?') . ': ' . ($why // '') . ')');
}
$buf = substr($buf, $p + 4);

$| = 1; select(STDERR); $| = 1;
$sel->add(\*STDIN);
my ($rc, $stop_at) = (1, 0);
my ($fh, $fname, $left) = (undef, '', 0);
sub done_file { close($fh); rename("$dir/$fname.part", "$dir/$fname"); $fh = undef; }
sub take {   # consume $buf: file bytes while a file is open, else whole lines
    while (length $buf) {
        if ($fh) {
            my $n = $left < length($buf) ? $left : length($buf);
            print $fh substr($buf, 0, $n); substr($buf, 0, $n) = ''; $left -= $n;
            done_file() if $left == 0;
            next;
        }
        my $i = index($buf, "\n");
        return if $i < 0;
        my $line = substr($buf, 0, $i + 1); substr($buf, 0, $i + 1) = '';
        if ($line =~ /^__FILE__ ([\w.-]+) (\d+)$/) {
            ($fname, $left) = ($1, $2);
            open($fh, '>', "$dir/$fname.part") or die "ffmpeg-proxy: write $dir/$fname.part: $!";
            binmode $fh;
            done_file() if $left == 0;
        } elsif ($line =~ /^__EXIT__ (-?\d+)/) { $rc = $1; }
        else { print STDERR $line; }
    }
}
LOOP: while (1) {
    if ($stop_at && time > $stop_at) { close($s); exit 255 }
    for my $r ($sel->can_read(0.5)) {
        if ($r == \*STDIN) {
            my $n = sysread(STDIN, my $in, 64);
            if ($n && $in =~ /q/ && !$stop_at) { shutdown($s, SHUT_WR); $stop_at = time + 5; }
            $sel->remove(\*STDIN) if !$n || $stop_at;
            next;
        }
        my $n = sysread($s, my $chunk, 65536);
        last LOOP unless $n;
        $buf .= $chunk; take();
    }
}
print STDERR $buf if length $buf && !$fh;
if ($fh) { close($fh); unlink("$dir/$fname.part"); }   # cut off mid-file: drop the partial file
# stopped by "q": the remote ffmpeg got SIGINT (exit 255); a local ffmpeg stopped by "q" exits 0
exit(0) if $stop_at && $rc == 255;
exit($rc < 0 ? 255 : $rc);
