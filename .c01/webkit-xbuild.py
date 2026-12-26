#!/usr/bin/env python3
"""Build WebKitGTK for GTK 4 (the WebKitGTK 6.0 API) 2.52 with the patches of rootfs/webkitgtk/ on the PC for the
phone, and install it there in place of Alpine's webkit2gtk-6.0 (2.54.2 in Alpine 3.25), whose files are kept in
/root/webkitgtk-6.0-alpine/. The libraries go into the files of Alpine's that the sonames' links name, so the
package's files stay as they are; the processes in /usr/libexec/webkitgtk-6.0 and the injected bundle are replaced
too. The typelibs, jsc, MiniBrowser and WebKitWebDriver stay Alpine's (introspection, the browser and the driver are
not built).

The configuration is Alpine's (aports 3.25 community/webkit2gtk-6.0,
/mnt/data/reference/webkit/alpine-3.25/webkit2gtk-6.0.APKBUILD): GTK 4, spell checking, speech synthesis, JIT,
JPEG XL; musl's malloc in place of the bundled mimalloc (less memory, and mimalloc's initial-exec TLS breaks dlopen
on musl); without documentation, journald logging, the sampling profiler and libbacktrace. Alpine builds every
architecture with clang and lld now, armv7 included.

The build runs in the cross environment of tools/mesa-pvr-xbuild.py (/mnt/data/build/c01-xbuild), with WebKit's
development packages added to the armv7 sysroot and CMake, Ruby, Perl, gperf and unifdef to the host root, in
/mnt/data/build/c01-xbuild/work-webkitgtk, from the tarball in /mnt/data/reference/webkit. A first build takes hours
and gigabytes of memory a compile job: --jobs defaults to 2 (the PC has 7 GB).

  tools/webkit-xbuild.py --no-install   # build only
  tools/webkit-xbuild.py                # build and install on the phone
  tools/webkit-xbuild.py --restore      # put Alpine's files back
  tools/webkit-xbuild.py --install-stage DIR   # install a CI build's stage (.../stage/usr): only the files
                                       # that differ from the phone's, xz-compressed over the console
  tools/webkit-xbuild.py --extra-patch FILE   # also FILE, after rootfs/webkitgtk's (a diagnostic patch kept
                                       # elsewhere); the next build without it takes it out again
"""

import argparse
import glob
import hashlib
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from c01usb import Phone  # noqa: E402

spec = importlib.util.spec_from_file_location("mesa_xbuild", os.path.join(HERE, "mesa-pvr-xbuild.py"))
xb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(xb)

VERSION = "2.52.6"
TARBALL = f"/mnt/data/reference/webkit/webkitgtk-{VERSION}.tar.xz"
# as recorded in /mnt/data/reference/README.md (matches the .sums file of webkitgtk.org)
SHA256 = "179a2ea3f8f6edd4be7f31fdc55afc57bd0729f1fba648c61d4181539ac116fc"
WORK = os.path.join(xb.X, "work-webkitgtk")
PATCHES = sorted(glob.glob(os.path.join(xb.ROOT, "rootfs", "webkitgtk", "*.patch")))
# the upstream commit the patches apply on, when it is not the release (rootfs/webkitgtk/README.md)
BASE = os.path.join(xb.ROOT, "rootfs", "webkitgtk", "BASE")
# Alpine's makedepends for the target, without introspection
SYSROOT_EXTRA = ("enchant2-dev flite-dev geoclue-dev gnutls-dev gst-plugins-bad-dev gst-plugins-base-dev gstreamer-dev "
                 "gtk4.0-dev hyphen-dev icu-dev lcms2-dev libavif-dev libgcrypt-dev libjpeg-turbo-dev libmanette-dev "
                 "libpng-dev libseccomp-dev libsecret-dev libsoup3-dev libwebp-dev libwpe-dev libwpebackend-fdo-dev "
                 "libxcomposite-dev libxml2-dev libxslt-dev libxt-dev mesa-dev openjpeg-dev pango-dev sqlite-dev "
                 "sysprof-dev woff2-dev libjxl-dev openssl-dev")
# and for the host: the generators WebKit runs while it builds
HOST_EXTRA = "cmake ruby ruby-getoptlong perl gperf unifdef glib-dev ninja-build ccache abuild rustup cargo-c"
# Ninja itself, not Alpine's samurai: samu crashed on a dry run of this build without its log (2026-12-04, after a
# dry run of ninja had deleted the log as too old for it), and recompiled 50-60 units at every build. The two keep
# logs of different versions, so a build directory stays with the one that built it.
NINJA = "/usr/lib/ninja-build/bin/ninja"
TOOLCHAIN = """set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR armv7l)
set(CMAKE_SYSROOT /sysroot)
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_C_COMPILER_TARGET armv7-alpine-linux-musleabihf)
set(CMAKE_CXX_COMPILER_TARGET armv7-alpine-linux-musleabihf)
set(CMAKE_AR llvm-ar)
set(CMAKE_RANLIB llvm-ranlib)
set(CMAKE_NM llvm-nm)
set(CMAKE_C_FLAGS_INIT "-march=armv7ve -mtune=cortex-a55 -mfpu=neon-vfpv4 -mfloat-abi=hard -mthumb -g1 -U_FORTIFY_SOURCE")
set(CMAKE_CXX_FLAGS_INIT "-march=armv7ve -mtune=cortex-a55 -mfpu=neon-vfpv4 -mfloat-abi=hard -mthumb -g1 -U_FORTIFY_SOURCE")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
# RELR packs the relative relocations; calls inside a library don't go through its PLT (weak symbols stay interposable)
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld -Wl,-z,pack-relative-relocs -Wl,-Bsymbolic-non-weak-functions")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_FIND_ROOT_PATH /sysroot)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_CROSSCOMPILING_EMULATOR qemu-arm;-L;/sysroot)
"""
OPTIONS = ("-DPORT=GTK -DCMAKE_BUILD_TYPE=Release -DCMAKE_SKIP_RPATH=ON -DCMAKE_INSTALL_PREFIX=/usr "
           "-DCMAKE_INSTALL_LIBDIR=lib -DENABLE_DOCUMENTATION=OFF -DENABLE_JOURNALD_LOG=OFF -DENABLE_MINIBROWSER=OFF "
           "-DENABLE_SAMPLING_PROFILER=OFF -DENABLE_SPELLCHECK=ON -DENABLE_SPEECH_SYNTHESIS=ON -DUSE_GTK4=ON "
           "-DUSE_LIBBACKTRACE=OFF -DUSE_SYSTEM_MALLOC=ON -DENABLE_INTROSPECTION=OFF "
           "-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache "
           "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON "
           "-DENABLE_WEBDRIVER=OFF "
           # WebRTC on GStreamer's webrtcbin, for calls in web apps; ICE through librice in the network process, as the
           # web process has no network in its sandbox
           "-DENABLE_WEB_RTC=ON -DUSE_GSTREAMER_WEBRTC=ON -DUSE_LIBRICE=ON "
           # the sandbox runs these programs on the phone; a cross build cannot look for them
           "-DBWRAP_EXECUTABLE=/usr/bin/bwrap -DDBUS_PROXY_EXECUTABLE=/usr/bin/xdg-dbus-proxy")
# pkgconf puts the sysroot before -I and -L only (freedesktop's rules), not before paths that name files on the phone
ENV = ("CCACHE_DIR=/work/ccache CCACHE_MAXSIZE=4G CCACHE_COMPRESS=true PKG_CONFIG_FDO_SYSROOT_RULES=1 PKG_CONFIG_SYSROOT_DIR=/sysroot "
       "PKG_CONFIG_LIBDIR=/sysroot/usr/lib/pkgconfig:/sysroot/usr/share/pkgconfig")
SETUP = f"{ENV} cmake -S /work/src -B /work/build -G Ninja -DCMAKE_TOOLCHAIN_FILE=/work/armv7.cmake {OPTIONS}"
# the files of the phone's package that ours replace, the libraries by their sonames' links (phone_files() resolves
# them: the names of the files change with every release)
PHONE = {
    "lib/libwebkitgtk-6.0.so.4": "/usr/lib/libwebkitgtk-6.0.so.4",
    "lib/libjavascriptcoregtk-6.0.so.1": "/usr/lib/libjavascriptcoregtk-6.0.so.1",
    "lib/webkitgtk-6.0/injected-bundle/libwebkitgtkinjectedbundle.so":
        "/usr/lib/webkitgtk-6.0/injected-bundle/libwebkitgtkinjectedbundle.so",
    "libexec/webkitgtk-6.0/WebKitWebProcess": "/usr/libexec/webkitgtk-6.0/WebKitWebProcess",
    "libexec/webkitgtk-6.0/WebKitNetworkProcess": "/usr/libexec/webkitgtk-6.0/WebKitNetworkProcess",
}
BACKUP = "/root/webkitgtk-6.0-alpine"
# librice's C libraries (rice-proto in the web process, rice-io in the network process), which Alpine does not package:
# built with cargo-c and a Rust toolchain of this release for the phone, installed into the sysroot for WebKit's build
# and shipped in the stage beside WebKit's
LIBRICE_VERSION = "0.4.3"
LIBRICE_URL = f"https://github.com/ystreet/librice/archive/refs/tags/v{LIBRICE_VERSION}.tar.gz"
# as recorded in /mnt/data/reference/README.md
LIBRICE_SHA256 = "4671e1835f9ab0f8d87e8d9e22b6bfb06f928aeae442841ab81881dff61e3f4b"
RUST = "1.100.1"
LIBRICE_WORK = os.path.join(xb.X, "work-librice")
LIBRICE_LIBS = ("librice-proto.so.0", "librice-io.so.0")
# applied to the release in this order: rootfs/librice/ of the phone repository, .c01/librice/ in the fork's tree
LIBRICE_PATCHES = sorted(glob.glob(os.path.join(xb.ROOT, "rootfs", "librice", "*.patch"))
                         or glob.glob(os.path.join(HERE, "librice", "*.patch")))
# the C compiler and linker for Rust's armv7 musl target: the phone's Alpine through the sysroot, musl linked
# dynamically (-crt-static below), as the toolchain file's flags
RUST_CC = """#!/bin/sh
exec clang --target=armv7-alpine-linux-musleabihf --sysroot=/sysroot -march=armv7ve -mtune=cortex-a55 -mfpu=neon-vfpv4 \\
	-mfloat-abi=hard -fuse-ld=lld "$@"
"""
LIBRICE_BUILD = f"""
[ -x /root/.cargo/bin/rustup ] || rustup-init -y -q --profile minimal --default-toolchain {RUST} --no-modify-path
export PATH=/root/.cargo/bin:$PATH
rustup toolchain install --profile minimal {RUST}
rustup target add --toolchain {RUST} armv7-unknown-linux-musleabihf
export RUSTUP_TOOLCHAIN={RUST}
export CARGO_TARGET_ARMV7_UNKNOWN_LINUX_MUSLEABIHF_LINKER=/work/rust-cc
export CC_armv7_unknown_linux_musleabihf=/work/rust-cc AR_armv7_unknown_linux_musleabihf=llvm-ar
export RUSTFLAGS="-C target-feature=-crt-static,+neon,+thumb2 -C target-cpu=cortex-a55"
export CARGO_HOME=/work/cargo-home CARGO_TARGET_DIR=/work/target
cd /work/src
rm -rf /work/stage
cargo cinstall --locked --release -p rice-proto --no-default-features --features "capi std rustls" \\
	--target armv7-unknown-linux-musleabihf --prefix /usr --libdir lib --destdir /work/stage
cargo cinstall --locked --release -p rice-io --no-default-features --features capi \\
	--target armv7-unknown-linux-musleabihf --prefix /usr --libdir lib --destdir /work/stage
rm /work/stage/usr/lib/librice-*.a
"""


def set_pgo(mode):
    """a build that makes a profile (mode "generate"), or one that uses the profile in the file mode: each in a
    work directory of its own, so that neither disturbs the plain build"""
    global WORK, SETUP, TOOLCHAIN
    if mode == "generate":
        if not glob.glob(os.path.join(xb.X, "x86_64/usr/lib/llvm22/lib/clang/22/lib/armv7-*/libclang_rt.profile*.a")):
            sys.exit("no profile runtime for the phone: unpack Alpine's armv7 compiler-rt of clang's version into x86_64/")
        WORK += "-pgogen"
        SETUP += " -DENABLE_LLVM_PROFILE_GENERATION=ON"
        TOOLCHAIN = re.sub(r'(?m)^# RELR.*\n(set\(CMAKE_SHARED_LINKER_FLAGS_INIT ).*',
                           r'\1"-fuse-ld=lld /work/pgo-dump.o")', TOOLCHAIN)
    else:
        WORK += "-pgo"
        os.makedirs(WORK, exist_ok=True)
        shutil.copy2(mode, os.path.join(WORK, "webkit.profdata"))
        digest = hashlib.sha256(open(mode, "rb").read()).hexdigest()
        SETUP = f": {digest}; {SETUP} -DUSE_PGO_PROFILE=ON -DPGO_PROFILE_PATH=/work/webkit.profdata"


def write_toolchain():
    """CMake's toolchain file, written only when its text changes: build.ninja depends on it, so a new time alone made
    every build re-run CMake. (The 50-60 units each build still recompiles come from WebCore's bindings: the step runs
    every time and gives about 40 generated JS*.h headers new times, and with them their copies in PrivateHeaders.)"""
    path = os.path.join(WORK, "armv7.cmake")
    if not os.path.isfile(path) or open(path).read() != TOOLCHAIN:
        open(path, "w").write(TOOLCHAIN)


def prepare(tree=None):
    """work-webkitgtk/src: the release with the patches of rootfs/webkitgtk/, which are kept in src/.c01-patches.
    With tree, a checked-out source tree (a branch of the fork): it is copied as it is, and no patch is applied."""
    # before anything is set up or a patch swapped in the release's tree
    if not tree and os.path.isfile(BASE):
        sys.exit(f"rootfs/webkitgtk applies on upstream commit {open(BASE).read().strip()[:10]} of webkitglib/2.52, not on "
                 f"the {VERSION} release: build the fork's c01-2.52-head (CI), or a tree with the patches, with --tree")
    xb.SYSROOT_PACKAGES += " " + SYSROOT_EXTRA
    xb.HOST_PACKAGES += " " + HOST_EXTRA
    xb.setup_env()
    os.makedirs(WORK, exist_ok=True)
    if tree:
        tree = os.path.abspath(tree)
        src = os.path.join(WORK, "src")
        try:
            rev = subprocess.check_output(["git", "-C", tree, "rev-parse", "HEAD"], text=True, stderr=subprocess.DEVNULL).strip()
        except (OSError, subprocess.CalledProcessError):
            rev = ""
        stamp = os.path.join(WORK, "setup.txt")
        base = f"tree {tree} {rev}\n{SETUP}\n{TOOLCHAIN}"
        if (os.path.isfile(os.path.join(src, "CMakeLists.txt")) and os.path.isfile(stamp)
                and open(stamp).read() == base):
            write_toolchain()
            return
        print("copying the source tree", flush=True)
        for d in ("src", "build", "stage"):
            shutil.rmtree(os.path.join(WORK, d), ignore_errors=True)
        def link_or_copy(a, b):
            try:
                os.link(a, b)
            except OSError:
                shutil.copy2(a, b)
        shutil.copytree(tree, src, symlinks=True, copy_function=link_or_copy,
                        ignore=shutil.ignore_patterns(".git"))
        open(stamp, "w").write(base)
        write_toolchain()
        return

    src = os.path.join(WORK, "src")
    applied = os.path.join(src, ".c01-patches")
    stamp = os.path.join(WORK, "setup.txt")
    base = f"{os.path.basename(TARBALL)} {SHA256}\n{SETUP}\n{TOOLCHAIN}"
    new = [(os.path.basename(p), open(p, "rb").read()) for p in PATCHES]
    # the first build's stamp, from before the patches were kept apart, holds the same set-up
    old_stamp = os.path.join(WORK, "patches.txt")
    if not os.path.isfile(stamp) and os.path.isfile(old_stamp) and open(old_stamp).read() == base:
        open(stamp, "w").write(base)
    if (os.path.isfile(os.path.join(src, "CMakeLists.txt")) and os.path.isfile(stamp) and
            open(stamp).read() == base):
        os.makedirs(applied, exist_ok=True)
        old = [(n, open(os.path.join(applied, n), "rb").read()) for n in sorted(os.listdir(applied))]
        same = 0
        while same < min(len(old), len(new)) and old[same] == new[same]:
            same += 1
        if same == len(old) == len(new) or xb.swap_patches(src, applied, old[same:], new[same:]):
            write_toolchain()
            return
    print("preparing the source", flush=True)
    if hashlib.sha256(open(TARBALL, "rb").read()).hexdigest() != SHA256:
        sys.exit(f"{TARBALL}: sha256 mismatch")
    for d in ("src", "build", "stage"):
        shutil.rmtree(os.path.join(WORK, d), ignore_errors=True)
    os.makedirs(src)
    subprocess.run(["tar", "-xJf", TARBALL, "-C", src, "--strip-components=1"], check=True)
    os.mkdir(applied)
    if not xb.swap_patches(src, applied, [], new):
        sys.exit("a patch does not apply to the release")
    open(stamp, "w").write(base)
    write_toolchain()


def build_librice():
    """librice into work-librice/stage and the sysroot, once for each version, toolchain and set of commands"""
    stamp = os.path.join(LIBRICE_WORK, "setup.txt")
    base = f"{LIBRICE_URL} {LIBRICE_SHA256}\n{RUST_CC}\n{LIBRICE_BUILD}" + "".join(
        f"\n{os.path.basename(p)}\n{open(p).read()}" for p in LIBRICE_PATCHES)
    stage = os.path.join(LIBRICE_WORK, "stage", "usr")
    if not (os.path.isfile(stamp) and open(stamp).read() == base and os.path.isfile(os.path.join(stage, "lib", LIBRICE_LIBS[0]))):
        print(f"building librice {LIBRICE_VERSION}", flush=True)
        os.makedirs(LIBRICE_WORK, exist_ok=True)
        tarball = os.path.join(LIBRICE_WORK, os.path.basename(LIBRICE_URL))
        if not os.path.isfile(tarball):
            urllib.request.urlretrieve(LIBRICE_URL, tarball + ".part")
            os.rename(tarball + ".part", tarball)
        if hashlib.sha256(open(tarball, "rb").read()).hexdigest() != LIBRICE_SHA256:
            sys.exit(f"{tarball}: sha256 mismatch")
        src = os.path.join(LIBRICE_WORK, "src")
        shutil.rmtree(src, ignore_errors=True)
        os.makedirs(src)
        subprocess.run(["tar", "-xzf", tarball, "-C", src, "--strip-components=1"], check=True)
        for patch in LIBRICE_PATCHES:
            if subprocess.run(["git", "apply", patch], cwd=src).returncode:
                sys.exit(f"{patch} does not apply to librice {LIBRICE_VERSION}")
        cc = os.path.join(LIBRICE_WORK, "rust-cc")
        open(cc, "w").write(RUST_CC)
        os.chmod(cc, 0o755)
        # as xb.in_env, with the PC's resolver: rustup and cargo download the toolchain and the crates
        cmd = ["bwrap", "--bind", os.path.join(xb.X, "x86_64"), "/", "--bind", xb.SYSROOT, "/sysroot",
               "--bind", LIBRICE_WORK, "/work", "--ro-bind", "/etc/resolv.conf", "/etc/resolv.conf",
               "--dev", "/dev", "--proc", "/proc", "--tmpfs", "/tmp", "--unshare-user", "--uid", "0", "--gid", "0",
               "--setenv", "HOME", "/root", "--setenv", "PATH", "/usr/lib/llvm22/bin:/usr/sbin:/usr/bin:/sbin:/bin",
               "/bin/sh", "-ec", f"{{ {LIBRICE_BUILD} }} > /work/build.log 2>&1"]
        if subprocess.run(cmd).returncode:
            sys.exit(f"librice failed: {LIBRICE_WORK}/build.log")
        open(stamp, "w").write(base)
    # into the sysroot, over the files and links of an earlier build
    for top, _, names in os.walk(stage):
        dst = os.path.join(xb.SYSROOT, "usr", os.path.relpath(top, stage))
        os.makedirs(dst, exist_ok=True)
        for name in names:
            src, out = os.path.join(top, name), os.path.join(dst, name)
            if os.path.lexists(out):
                os.remove(out)
            if os.path.islink(src):
                os.symlink(os.readlink(src), out)
            else:
                shutil.copy2(src, out)
    return stage


def build(jobs):
    xb.WORK = WORK
    xb.TREE = None
    if not os.path.isfile(os.path.join(WORK, "build", "build.ninja")):
        print("configuring", flush=True)
        if WORK.endswith("-pgogen"):
            shutil.copy2(os.path.join(HERE, "pgo-dump.c"), WORK)
            xb.in_env("clang --target=armv7-alpine-linux-musleabihf --sysroot=/sysroot -march=armv7ve -mfloat-abi=hard "
                      "-mfpu=neon-vfpv4 -mthumb -Os -fPIC -c /work/pgo-dump.c -o /work/pgo-dump.o")
        xb.in_env(f"{SETUP} > /work/setup.log 2>&1")
    print(f"building with {jobs} jobs (log {WORK}/build.log)", flush=True)
    xb.in_env(f"{ENV} {NINJA} -C /work/build -k 0 -j{jobs} > /work/build.log 2>&1")
    xb.in_env("rm -rf /work/stage /work/symbols && mkdir /work/symbols && "
              "DESTDIR=/work/stage cmake --install /work/build > /work/install.log 2>&1")
    stage = os.path.join(WORK, "stage", "usr")
    # librice's libraries beside WebKit's, their sonames' links with them
    rice = os.path.join(LIBRICE_WORK, "stage", "usr", "lib")
    for name in LIBRICE_LIBS:
        real = os.path.basename(os.path.realpath(os.path.join(rice, name)))
        shutil.copy2(os.path.join(rice, real), os.path.join(stage, "lib", real))
        os.symlink(real, os.path.join(stage, "lib", name))
        xb.in_env(f"llvm-strip --strip-unneeded /work/stage/usr/lib/{real}")
    for rel in PHONE:
        path = os.path.join(stage, rel)
        if not os.path.exists(path):
            sys.exit(f"the build made no {rel}")
        real = os.path.realpath(path)
        inside = f"/work/stage/usr/{os.path.relpath(real, stage)}"
        # its symbols by address, demangled, kept before the strip so that a profile taken on the phone can be
        # named: symbols/<file>-<first 8 of the stripped file's md5>.nm.gz
        xb.in_env(f"llvm-nm -n -C --defined-only {inside} > /work/symbols/next.nm && gzip -f /work/symbols/next.nm")
        xb.in_env(f"llvm-strip --strip-unneeded {inside}")
        md5 = hashlib.md5(open(real, "rb").read()).hexdigest()[:8]
        os.replace(os.path.join(WORK, "symbols", "next.nm.gz"),
                   os.path.join(WORK, "symbols", f"{os.path.basename(real)}-{md5}.nm.gz"))
        # no run-time search path may name the build's sysroot; the assertion messages of libstdc++'s headers
        # (their source file names) do, harmlessly
        xb.in_env(f"llvm-readelf -d {inside} | grep -E 'RPATH|RUNPATH' > /work/rpath.txt || true")
        if "/sysroot" in open(os.path.join(WORK, "rpath.txt")).read():
            sys.exit(f"{real} searches its libraries under /sysroot, the build's sysroot")
    print(f"built in {stage}: " + ", ".join(f"{rel} {hashlib.md5(open(os.path.join(stage, rel), 'rb').read()).hexdigest()[:8]}"
                                            for rel in PHONE))
    return stage


def phone_files(p):
    """PHONE with the files on the phone that its paths name, the links followed"""
    # a subshell: Phone.run's shell is the console's, which exit would end
    paths = " ".join(PHONE.values())
    out, code = p.run(f"(for f in {paths}; do test -e $f && readlink -f $f || exit 1; done)", 30)
    files = out.split()
    if code or len(files) != len(PHONE):
        sys.exit(f"a file of webkit2gtk-6.0 is missing on the phone:\n{out}")
    return dict(zip(PHONE, files))


def send(p, src, dst):
    """src to the phone's dst, xz-compressed (a third of the bytes over the console), unpacked next to it, checked
    against its md5 and renamed over it"""
    md5 = hashlib.md5(open(src, "rb").read()).hexdigest()
    packed = subprocess.run(["xz", "-T0", "-6", "-c", src], capture_output=True, check=True).stdout
    if not p.upload_verified(packed, f"{dst}.new.xz"):
        sys.exit("upload failed")
    out, code = p.run(f"unxz -c {dst}.new.xz > {dst}.new; r=$?; rm -f {dst}.new.xz; [ $r = 0 ] && "
                      f"md5sum {dst}.new", 120)
    if code or md5 not in out:
        p.run(f"rm -f {dst}.new", 30)
        sys.exit(f"unpacking {dst} failed: {out}")
    # the data on the disk before the name: renamed first, a reset before the writeback (30 s) left a library of
    # the right size and wrong bytes (2026-12-23, a watchdog reset 2 min after an install)
    out, code = p.run(f"chmod 755 {dst}.new && sync {dst}.new && mv {dst}.new {dst} && sync {os.path.dirname(dst)}",
                      120)
    if code:
        sys.exit(f"install of {dst} failed: {out}")


def install_extra(p, stage):
    """librice's libraries of the stage, when it has them (no Alpine package of the phone has them): each library
    file and its soname's link in /usr/lib"""
    for name in LIBRICE_LIBS:
        link = os.path.join(stage, "lib", name)
        if not os.path.lexists(link):
            continue
        real = os.path.basename(os.path.realpath(link))
        if real == name:
            # a CI artifact's zip keeps no links: the soname is a copy of the versioned file
            versioned = sorted(f for f in os.listdir(os.path.join(stage, "lib")) if f.startswith(name + "."))
            if not versioned:
                sys.exit(f"{link}: no versioned file beside it")
            real = versioned[-1]
        src, dst = os.path.join(stage, "lib", real), f"/usr/lib/{real}"
        md5 = hashlib.md5(open(src, "rb").read()).hexdigest()
        out, _ = p.run(f"md5sum {dst} 2>/dev/null", 30)
        if md5 in out:
            print("unchanged", dst, flush=True)
        else:
            print("installing", dst, flush=True)
            send(p, src, dst)
        out, code = p.run(f"ln -sfn {real} /usr/lib/{name}.new && mv -T /usr/lib/{name}.new /usr/lib/{name} && "
                          f"sync /usr/lib", 30)
        if code:
            sys.exit(f"the link /usr/lib/{name} failed: {out}")


def install(stage):
    """Put the files of stage that differ from the phone's in place (send()), the extra libraries first."""
    p = Phone()
    install_extra(p, stage)
    files = phone_files(p)
    p.keep_alpine([(dst, f"{BACKUP}/{os.path.basename(dst)}") for dst in files.values()])
    out, code = p.run("md5sum " + " ".join(files.values()), 60)
    have = {words[1]: words[0] for words in (line.split() for line in out.splitlines()) if len(words) == 2}
    for rel, dst in files.items():
        src = os.path.join(stage, rel)
        md5 = hashlib.md5(open(src, "rb").read()).hexdigest()
        if have.get(dst) == md5:
            print("unchanged", dst, flush=True)
            continue
        print("installing", dst, flush=True)
        send(p, src, dst)
    out, _ = p.run("md5sum " + " ".join(files.values()), 60)
    print(out.strip())


def restore():
    p = Phone()
    files = phone_files(p)
    p.restore_alpine([(dst, f"{BACKUP}/{os.path.basename(dst)}") for dst in files.values()])
    out, code = p.run("md5sum " + " ".join(files.values()), 120)
    print(out.strip())
    if code:
        sys.exit("restore failed")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--no-install", action="store_true", help="build only")
    ap.add_argument("--restore", action="store_true", help="put Alpine's files back on the phone")
    ap.add_argument("--configure-only", action="store_true", help="set up the roots and run CMake, then stop")
    ap.add_argument("--jobs", type=int, default=2, help="parallel compile jobs (default 2: the PC has 7 GB)")
    ap.add_argument("--extra-patch", action="append", default=[], metavar="FILE",
                    help="apply FILE after the patches of rootfs/webkitgtk (repeatable)")
    ap.add_argument("--tree", metavar="DIR",
                    help="build a checked-out source tree as it is (a branch of the fork), without a tarball or patches")
    ap.add_argument("--install-stage", metavar="DIR",
                    help="install a stage built elsewhere (the usr/ of a CI artifact) without building")
    ap.add_argument("--pgo", metavar="generate|FILE",
                    help="generate: a build that writes a profile (C01_PROFILE_DIR); FILE: a build with that merged profile")
    args = ap.parse_args()
    if args.pgo:
        set_pgo(args.pgo)
    PATCHES.extend(os.path.abspath(p) for p in args.extra_patch)
    if args.restore:
        restore()
        return
    if args.install_stage:
        install(os.path.abspath(args.install_stage))
        return
    if not shutil.which("bwrap"):
        sys.exit("bwrap (bubblewrap) is needed")
    prepare(args.tree)
    build_librice()
    if args.configure_only:
        xb.WORK = WORK
        xb.TREE = None
        xb.in_env(f"{SETUP} > /work/setup.log 2>&1")
        print(f"configured: {WORK}/build")
        return
    stage = build(args.jobs)
    if not args.no_install:
        install(stage)


if __name__ == "__main__":
    main()
