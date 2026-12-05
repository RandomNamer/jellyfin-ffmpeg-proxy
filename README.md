# jellyfin-ffmpeg-proxy

A stand-in for Jellyfin's `ffmpeg` that lets Jellyfin use an ffmpeg it can't drive on its own, and optionally runs
the transcodes on another machine.

It lives in a copy of the jellyfin-ffmpeg folder that is bind-mounted over the container's `/usr/lib/jellyfin-ffmpeg`,
so a different ffmpeg is a folder swap and a container restart; nothing in the image changes.

## What it does

1. **Jellyfin 10.9 on ffmpeg 7/8.** 10.9 reads `ffmpeg -filters` with a pattern that expects three flag columns.
   ffmpeg 7 dropped the "command support" column, so 10.9 finds no filters at all and builds software pipelines
   (CPU scaling, no GPU tone mapping or overlay). For that one call the proxy puts the missing column back, and 10.9
   detects the same decoders, encoders, filters and hwaccels as on ffmpeg 6.0.1.
2. **A smaller start-up probe (optional).** Jellyfin opens every input with `-analyzeduration 200M -probesize 1G`.
   A file with PGS subtitles is then read up to 1 GB before the first frame, because a PGS track has no parameters
   until its first subtitle. Only burning a graphical subtitle in needs them. With `PROBESIZE=100M` and
   `ANALYZEDURATION=10M` in `ffproxy.conf`, HLS transcodes that don't burn a graphical subtitle in get those values
   (the proxy notes it in the transcode log: `ffmpeg-proxy: probing with …`).
3. **Offloading transcodes (optional, `ffoffload`).** With `REMOTE=host:port` in `ffproxy.conf`, HLS transcodes go
   to `ffoffload serve` on another machine (tested: a Mac Studio with VideoToolbox). It rewrites the QSV/VAAPI pipeline
   for VideoToolbox and reads the same media library from its own mount. The segments come back in the connection the
   proxy's `ffoffload run` opened (the remote ffmpeg PUTs them to a receiver on the server's loopback), and `run` writes
   them into Jellyfin's transcode folder, so Jellyfin serves them as usual. The remote side never connects out. The
   job's stderr streams back, and Jellyfin's stop stops the remote job: on "q" the remote ffmpeg finishes the segment
   it is writing and `run` exits when it has (as a local ffmpeg would, so the next job never overlaps it); on a kill it
   stops at once. The job runs locally if the server doesn't connect within 2 s, doesn't take the job within 6 s, or
   refuses it because it can't read the input (for instance, the media share isn't mounted there).

Every other call runs the real ffmpeg with its arguments untouched (`exec "$REAL" "$@"`).

## Install

`ffoffload.go` is one Go file with no dependencies; build it once per platform:

```
CGO_ENABLED=0 GOOS=linux GOARCH=amd64 go build -trimpath -ldflags='-s -w' -o ffoffload ffoffload.go   # for the container
go build -trimpath -o bin/ffoffload ffoffload.go                                                       # on the Mac
```

```
cp -a /usr/lib/jellyfin-ffmpeg/. /srv/jellyfin-ffmpeg/8.1.3/        # or the usr/lib/jellyfin-ffmpeg of a .deb
mv /srv/jellyfin-ffmpeg/8.1.3/ffmpeg /srv/jellyfin-ffmpeg/8.1.3/ffmpeg.real
install -m 755 ffmpeg ffoffload /srv/jellyfin-ffmpeg/8.1.3/          # ffoffload only for the offload
ln -sfn 8.1.3 /srv/jellyfin-ffmpeg/current
docker run … -v /srv/jellyfin-ffmpeg/current:/usr/lib/jellyfin-ffmpeg:ro …
```

`ffproxy.conf` in that folder (all optional):

```
PROBESIZE=100M                     # smaller start-up probe, see above
ANALYZEDURATION=10M
REMOTE=192.168.50.99:8799          # the ffoffload server
```

On the remote machine: a macOS jellyfin-ffmpeg (portable build) and the media library mounted at the path given with
`-map`, then

```
bin/ffoffload serve -ffmpeg jellyfin-ffmpeg/ffmpeg -listen 192.168.50.99:8799 -allow 192.168.50.197 \
    -map /medialibrary/=/Volumes/medialibrary/ -log ~/Library/Logs/jellyfin-offload/jobs.log
```

As a LaunchAgent, start it through `/bin/bash -c 'exec bin/ffoffload serve …'`: macOS then files its privacy grants
(network volumes) under bash, so they are given once and hold across rebuilds; a rebuilt binary started directly would
be asked again. Until the grant is given, the server refuses jobs whose input it can't read within 3 s, and they run
locally. `ffoffload translate < args` prints the Mac command for NUL-separated Jellyfin arguments (a dry run). One
server can serve several Jellyfins. It doesn't authenticate: it accepts only the IPs given with `-allow`, so keep it on
a trusted LAN.

## History

The 2024 version forwarded the calls to the Mac (then the M4) over `sshpass` and ran them with the macOS ffmpeg.
Probing, remuxing and CPU transcoding worked, and CPU transcoding on the M4 was a little faster than the N100's
iGPU, but hardware acceleration never started: Jellyfin 10.9 could not read the newer ffmpeg's filter list,
so it built software pipelines. This version puts the missing filter column back, so 10.9 builds its QSV
pipelines, and the offload translates them to VideoToolbox.
