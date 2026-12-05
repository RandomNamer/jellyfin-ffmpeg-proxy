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
2. **Offloading transcodes (optional, `mac-offload/`).** With `REMOTE=host:port` in `ffproxy.conf`, HLS transcodes go
   to a job server on another machine (tested: a Mac Studio with VideoToolbox). It rewrites the QSV/VAAPI pipeline for
   VideoToolbox, reads the same media library from its own mount, and sends the segments back by HTTP into
   Jellyfin's transcode folder, so Jellyfin serves them as usual. The job's stderr streams back, and Jellyfin's stop
   ("q" or a signal) stops the remote job. If the job server doesn't answer within 2 s, the job runs locally.

Every other call runs the real ffmpeg with its arguments untouched (`exec "$REAL" "$@"`).

## Install

```
cp -a /usr/lib/jellyfin-ffmpeg/. /srv/jellyfin-ffmpeg/8.1.3/        # or the usr/lib/jellyfin-ffmpeg of a .deb
mv /srv/jellyfin-ffmpeg/8.1.3/ffmpeg /srv/jellyfin-ffmpeg/8.1.3/ffmpeg.real
install -m 755 ffmpeg ffmpeg-remote.pl /srv/jellyfin-ffmpeg/8.1.3/
ln -sfn 8.1.3 /srv/jellyfin-ffmpeg/current
docker run … -v /srv/jellyfin-ffmpeg/current:/usr/lib/jellyfin-ffmpeg:ro …
```

The offload also needs `ffproxy.conf` (`REMOTE=192.168.50.99:8799`) in that folder, `mac-offload/putrecv.py` running
on the Jellyfin host with the host path of Jellyfin's transcode folder, and `mac-offload/macff.py` on the remote
machine with a macOS jellyfin-ffmpeg (portable build) and the media library mounted. Neither server authenticates:
each accepts only the IPs given with `--allow`, so keep them on a trusted LAN.

## History

The 2024 version forwarded the calls to the Mac (then the M4) over `sshpass` and ran them with the macOS ffmpeg.
Probing, remuxing and CPU transcoding worked, and CPU transcoding on the M4 was a little faster than the N100's
iGPU, but hardware acceleration never started: Jellyfin 10.9 could not read the newer ffmpeg's filter list,
so it built software pipelines. This version puts the missing filter column back, so 10.9 builds its QSV
pipelines, and the offload translates them to VideoToolbox.
