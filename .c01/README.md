# `.c01` — build and package the fork

This branch is upstream WebKitGTK 2.52.6 plus the C01 Plus series (32-bit ARMv7 JIT enabled).
The tools here build it for the phone in a cross environment and package the result as an Alpine `.apk`:

- `webkit-xbuild.py --tree . --jobs N` — copy this tree, build it against Alpine 3.25's armv7 sysroot
  (the cross root in `/mnt/data/build/c01-xbuild`), and leave the result in `work-webkitgtk/stage/usr`.
- `webkit-apk.py --stage … --version 2.52.6 --key c01.rsa` — assemble the `.apk` the way abuild does.
- `.github/workflows/build.yml` — the same on a public GitHub runner (4 vCPU, 16 GB), `.apk` as an artifact.

The series: hidden page's tiles released; texture pool and swap chain flushed; Skia's GPU resources purged on
hide; PipeWire cameras (caps without a frame rate, orientation, facing mode); media source buffers sized to the
phone's memory; `C.UTF-8` reported as `en-US`; a GTK 4 window's real size; segment seeks only where the demuxer
pulls. 2.52.6 is the last release with the ARMv7 JIT; 2.54 removed its code.
