#!/usr/bin/env python3
"""Build Mesa's PowerVR Vulkan driver on the PC for the phone (armv7, musl) and install it there in /opt/<name>,
with Zink (OpenGL and OpenGL ES on that Vulkan driver), EGL and GBM; the Wayland platform for EGL and Vulkan (EGL
also has surfaceless, drm and device), and the X11 platform with GLX: programs linked to libGL.so.1, as WebKitGTK is,
then load our libGL and no second Mesa with it. EGL's default platform stays surfaceless, as it is without X11 (there
is no X server on the phone). With --shim also Mesa's drm-shim for the driver, lib/libpowervr_noop_drm_shim.so: in
LD_PRELOAD it answers the driver's ioctls itself, so shaders compile without the GPU (tools/shaderdb-run.sh). It builds
with musl only with Mesa's fix of branch drm-shim-musl (e15e60b15 in /mnt/data/upstream/mesa), which neither the
release nor the older branches have.

The same driver as tools/mesa-pvr-build.py builds on the phone (Mesa 26.2.4 + the patches of rootfs/mesa/), built
here in minutes. No root and no change to the PC's system: everything lives in /mnt/data/build/c01-xbuild (about 3 GB):
- x86_64/        an Alpine 3.24 root with clang/LLVM 22, lld, libclc, SPIRV-LLVM-Translator, meson and qemu-arm;
                 the builds run inside it through bubblewrap, in an unprivileged user namespace;
- sysroot-armv7-<release>/ the armv7 packages of the phone's Alpine release (ALPINE) that the driver links against
                 (musl, libdrm, zlib, zstd, udev, expat, SPIRV-Tools, libstdc++, the Wayland and X11 client libraries)
                 and gcc's runtime for clang; the other tools add their own;
- work/          the source, the native build of Mesa's OpenCL C compiler (mesa_clc) and the armv7 build.
Mesa wants LLVM for the target whenever it builds mesa_clc itself, so mesa_clc is built for the PC first and the
driver then with -Dmesa-clc=system and without LLVM (the driver does not use it at run time). The other two
build-time compilers, vtn_bindgen2 and pco_clc, write NIR in the layout of the machine they run on, so they are
built for armv7 and run under qemu-arm (meson's exe_wrapper; rootfs/mesa/0003).

  tools/mesa-pvr-xbuild.py                # the release with rootfs/mesa/: set up what is missing, build, install
                                          # on the phone as /opt/mesa-pvr-26.2.4 (in work/)
  tools/mesa-pvr-xbuild.py --no-install   # build only (result in /mnt/data/build/c01-xbuild/work/stage)
  tools/mesa-pvr-xbuild.py --clean        # fresh source and build directories first
  tools/mesa-pvr-xbuild.py --tree /mnt/data/upstream/mesa/main --prefix /opt/mesa-main
                                          # a Mesa git tree as it is (our commits on it), in work-mesa-main/
  tools/mesa-pvr-xbuild.py --tree ... --prefix /opt/mesa-prof --release --unwind
                                          # with line tables and their call frame information (.debug_frame),
                                          # so that perf record --call-graph dwarf follows the calls through Mesa
The driver in use, /opt/mesa-pvr, is replaced only when --prefix names it (rootfs/mesa/README.md says which build
it is); the build it replaces stays as /opt/mesa-pvr-prev (rename the two back to return to it).

Using the driver on the phone: see tools/mesa-pvr-build.py and rootfs/mesa/README.md.
"""
import argparse
import glob
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import tarfile
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from c01usb import Phone  # noqa: E402

ROOT = os.path.dirname(HERE)
X = "/mnt/data/build/c01-xbuild"
APK = os.path.join(ROOT, "rootfs", ".download", "apkstatic", "sbin", "apk.static")
# the phone's Alpine release, whose armv7 packages make the sysroot; the x86_64 build root stays on 3.24 (its clang
# 22 and tools do not depend on the target's release)
ALPINE = "3.25"
MIRROR = f"https://dl-cdn.alpinelinux.org/alpine/v{ALPINE}"
HOST_MIRROR = "https://dl-cdn.alpinelinux.org/alpine/v3.24"
MINI_URL = f"{HOST_MIRROR}/releases/x86_64/alpine-minirootfs-3.24.2-x86_64.tar.gz"
# the armv7 minirootfs of each release, for its signing keys (armv7 packages are signed with the armv7 keys)
ARMV7_MINIS = {
    "3.24": ("alpine-minirootfs-3.24.2-armv7.tar.gz",
             "5552f1ef2398cee46ef2cf733f8f1258f39a77ad065dfd47282fc0df9fe1976c"),
    "3.25": ("alpine-minirootfs-3.25.0-armv7.tar.gz",
             "0bfc1d72e51e9549422457c6af82d9372bf9eb843da3750a81b74af71b05cc8f"),
}
SYSROOT = os.path.join(X, f"sysroot-armv7-{ALPINE}")
MINI_SHA256 = "c5ca053cfe1d85c5b96dff8b9bc57045f7f184a30ffb6b65776409ca90388677"
HOST_PACKAGES = ("build-base clang22 llvm22-dev clang22-dev libclc-dev spirv-llvm-translator-dev spirv-tools-dev "
                 "lld meson samurai python3 py3-mako py3-yaml py3-packaging py3-ply bison flex pkgconf zlib-dev qemu-arm "
                 "zstd-dev expat-dev libdrm-dev eudev-dev linux-headers wayland-dev wayland-protocols"
                 " libx11-dev libxext-dev libxcb-dev libxshmfence-dev libxxf86vm-dev libxrandr-dev libxfixes-dev")
SYSROOT_PACKAGES = ("musl-dev gcc libstdc++-dev libdrm-dev zlib-dev zstd-dev eudev-dev expat-dev spirv-tools-dev "
                    "linux-headers wayland-dev wayland-protocols libx11-dev libxext-dev libxcb-dev libxshmfence-dev libxxf86vm-dev libxrandr-dev libxfixes-dev")

MESA_VERSION = "26.2.4"
MESA_URL = f"https://mesa.freedesktop.org/archive/mesa-{MESA_VERSION}.tar.xz"
MESA_SHA512 = ("42e793561661a567e72c7324d071ab9f82d3a9f1e000827ed989b8d5fcc2cd16"
               "e50c02808d43465b3135c25a3cad77649ba0bf9e35d95b848f8fc8d8b9ce327c")
MESA_TARBALL = os.path.join(ROOT, "out", f"mesa-{MESA_VERSION}.tar.xz")
PATCHES = sorted(glob.glob(os.path.join(ROOT, "rootfs", "mesa", "*.patch")))

COMMON = ("-Dvulkan-drivers=imagination -Dgallium-drivers=zink -Dplatforms=x11,wayland -Degl-native-platform=surfaceless -Dglx=dri -Degl=enabled -Dgbm=enabled "
          "-Dopengl=true -Dgles1=enabled -Dgles2=enabled -Dglvnd=disabled -Dvulkan-layers= -Dvideo-codecs= "
          "-Dbuild-tests=false -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled")
NATIVE_OPTIONS = f"{COMMON} --buildtype=release -Dllvm=enabled -Dshared-llvm=enabled -Dmesa-clc=enabled -Dprecomp-compiler=enabled"
NATIVE_TOOLS = ("src/compiler/clc/mesa_clc",)
CROSS_OPTIONS = (f"{COMMON} --prefix=/opt/mesa-pvr --buildtype=plain -Doptimization=2 -Ddebug=false -Db_ndebug=false "
                 "-Dllvm=disabled -Dmesa-clc=system -Dprecomp-compiler=enabled -Dzstd=enabled -Dexpat=enabled")
# hard-float ABI as Alpine's armv7; NEON, which the Cortex-A55 has: Mesa's NEON code turns it on with a GCC
# pragma that clang ignores. The cpu names the ICD file (powervr_mesa_icd.<cpu>.json) as a build on the phone does.
# meson's Wayland module wants a wayland-scanner of the version of the target's libwayland, which the build root (an
# older Alpine) need not have: the sysroot's own, under qemu-arm
CROSS_FILE = """[binaries]
wayland-scanner = ['qemu-arm', '-L', '/sysroot', '/sysroot/usr/bin/wayland-scanner']
c = ['clang', '--target=armv7-alpine-linux-musleabihf', '--sysroot=/sysroot']
cpp = ['clang++', '--target=armv7-alpine-linux-musleabihf', '--sysroot=/sysroot']
ar = 'llvm-ar'
strip = 'llvm-strip'
pkg-config = 'pkg-config'
exe_wrapper = ['qemu-arm', '-L', '/sysroot']

[built-in options]
c_args = ['-march=armv7-a', '-mfpu=neon', '-mfloat-abi=hard']
cpp_args = ['-march=armv7-a', '-mfpu=neon', '-mfloat-abi=hard']
c_link_args = ['-fuse-ld=lld']
cpp_link_args = ['-fuse-ld=lld']

[properties]
sys_root = '/sysroot'
pkg_config_libdir = '/sysroot/usr/lib/pkgconfig:/sysroot/usr/share/pkgconfig'

[host_machine]
system = 'linux'
cpu_family = 'arm'
cpu = 'armv7l'
endian = 'little'
"""


def apk_add(root, arch, keys, packages, initdb=False):
    # the x86_64 root is the build host's, on its own release; armv7 roots are the phone's
    mirror = HOST_MIRROR if arch == "x86_64" else MIRROR
    cmd = [APK, "--arch", arch, "--root", root, "--keys-dir", keys, "-X", f"{mirror}/main", "-X", f"{mirror}/community",
           "--no-scripts", "--no-cache", "--usermode", "-U"] + (["--initdb"] if initdb else []) + ["add"] + packages.split()
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"apk add failed:\n{r.stdout[-2000:]}{r.stderr[-2000:]}")


def missing(root, packages):
    """the packages of the list that the root does not have yet: neither installed under that name nor provided by an
    installed package (lld is lld22's)"""
    db = os.path.join(root, "lib/apk/db/installed")
    have = set()
    if os.path.isfile(db):
        for line in open(db):
            if line.startswith("P:"):
                have.add(line[2:].strip())
            elif line.startswith("p:"):
                have.update(p.split("=")[0] for p in line[2:].split())
    return " ".join(p for p in packages.split() if p not in have)


def setup_env():
    host = os.path.join(X, "x86_64")
    if not os.path.isfile(os.path.join(host, "usr/lib/llvm22/bin/clang")):
        print("setting up the x86_64 build root")
        mini = os.path.join(X, "dl", os.path.basename(MINI_URL))
        if not os.path.isfile(mini):
            os.makedirs(os.path.dirname(mini), exist_ok=True)
            urllib.request.urlretrieve(MINI_URL, mini)
        if hashlib.sha256(open(mini, "rb").read()).hexdigest() != MINI_SHA256:
            sys.exit(f"{mini}: sha256 mismatch")
        shutil.rmtree(host, ignore_errors=True)
        os.makedirs(host)
        subprocess.run(["tar", "-xzf", mini, "-C", host], check=True)
        apk_add(host, "x86_64", os.path.join(host, "etc/apk/keys"), HOST_PACKAGES)
    sysroot = SYSROOT
    if not os.path.isdir(os.path.join(sysroot, "usr/lib/gcc/armv7-alpine-linux-musleabihf")):
        print(f"setting up the armv7 sysroot of Alpine {ALPINE}")
        name, sha256 = ARMV7_MINIS[ALPINE]
        mini = os.path.join(ROOT, "rootfs", ".download", name)
        if not os.path.isfile(mini):
            os.makedirs(os.path.dirname(mini), exist_ok=True)
            urllib.request.urlretrieve(f"{MIRROR}/releases/armv7/{name}", mini + ".part")
            os.rename(mini + ".part", mini)
        if hashlib.sha256(open(mini, "rb").read()).hexdigest() != sha256:
            sys.exit(f"{mini}: sha256 mismatch")
        shutil.rmtree(sysroot, ignore_errors=True)
        os.makedirs(sysroot)
        subprocess.run(["tar", "-xzf", mini, "-C", sysroot, "./etc/apk/keys"], check=True)
        apk_add(sysroot, "armv7", os.path.join(sysroot, "etc/apk/keys"), SYSROOT_PACKAGES, initdb=True)
    # packages added to the lists after a root was set up
    for root, arch, packages in ((host, "x86_64", HOST_PACKAGES), (sysroot, "armv7", SYSROOT_PACKAGES)):
        add = missing(root, packages)
        if add:
            print(f"adding to the {arch} root: {add}")
            apk_add(root, arch, os.path.join(root, "etc/apk/keys"), add)

# the work directory, the git tree built instead of the release (None: the release with rootfs/mesa/), the prefix,
# whether to leave assertions out, whether to build the drm-shim and whether to keep the call frame information
WORK = os.path.join(X, "work")
JOBS = None
TREE = None
PREFIX = "/opt/mesa-pvr-26.2.4"
DEFAULT = "/opt/mesa-pvr"      # the driver in use: its previous build is kept as DEFAULT-prev
RELEASE = False
SHIM = False
UNWIND = False


def in_env(cmd):
    """run a shell command inside the x86_64 build root (/work, a tree as /work/src, and /sysroot bound in)

    The build directories of a work directory (WORK/build*) go when the sysroot is another release's: meson and ninja
    would keep objects and configurations made against the old one, as /sysroot is the same path in both. The tool
    then starts again from the beginning, as it may have decided on a build directory that is no longer there."""
    mark = os.path.join(WORK, "sysroot.txt")
    if os.path.isdir(WORK) and (not os.path.isfile(mark) or open(mark).read() != SYSROOT):
        gone = [d for d in sorted(glob.glob(os.path.join(WORK, "build*"))) if os.path.isdir(d) and not os.path.islink(d)]
        for d in gone:
            print(f"removing {d}: built against another sysroot than {SYSROOT}", flush=True)
            shutil.rmtree(d)
        open(mark, "w").write(SYSROOT)
        if gone:
            print("starting again", flush=True)
            os.execv(sys.executable, [sys.executable] + sys.argv)
    tree = ["--bind", TREE, "/work/src"] if TREE else []
    bwrap = ["bwrap", "--bind", os.path.join(X, "x86_64"), "/", "--bind", SYSROOT, "/sysroot",
             "--bind", WORK, "/work"] + tree + ["--dev", "/dev", "--proc", "/proc", "--tmpfs", "/tmp",
             "--unshare-user", "--uid", "0", "--gid", "0", "--setenv", "HOME", "/root",
             "--setenv", "PATH", "/work/native-bin:/usr/lib/llvm22/bin:/usr/sbin:/usr/bin:/sbin:/bin", "/bin/sh", "-ec", cmd]
    if subprocess.run(bwrap).returncode:
        sys.exit(f"failed: {cmd}")


def swap_patches(src, applied, old, new):
    """reverse the patches in old (last first), then apply those in new; False when one does not apply"""
    for name, data in reversed(old):
        print("reversing", name)
        if subprocess.run(["git", "apply", "-R"], input=data, cwd=src).returncode:
            return False
        os.remove(os.path.join(applied, name))
    for name, data in new:
        print("applying", name)
        if subprocess.run(["git", "apply"], input=data, cwd=src).returncode:
            return False
        open(os.path.join(applied, name), "wb").write(data)
    return True


def prepare_source(clean):
    if TREE:
        if clean:
            for d in ("build-native", "build-armv7", "native-bin", "stage"):
                shutil.rmtree(os.path.join(WORK, d), ignore_errors=True)
        os.makedirs(os.path.join(WORK, "src"), exist_ok=True)
        return
    _prepare_release(clean)


def _prepare_release(clean):
    """work/src: the Mesa release with the patches of rootfs/mesa/, which are kept in work/src/.c01-patches.

    After a change to the patches, the ones from the first changed patch on are reversed and applied again in
    place, so the builds only redo what that touches. A fresh source and fresh builds otherwise.
    """
    work = WORK
    src = os.path.join(work, "src")
    applied = os.path.join(src, ".c01-patches")
    new = [(os.path.basename(p), open(p, "rb").read()) for p in PATCHES]
    if not clean and os.path.isdir(applied):
        old = [(n, open(os.path.join(applied, n), "rb").read()) for n in sorted(os.listdir(applied))]
        same = 0
        while same < min(len(old), len(new)) and old[same] == new[same]:
            same += 1
        if same == len(old) == len(new):
            return
        # mesa_clc is rebuilt too, in case a patch touches it (an incremental build)
        shutil.rmtree(os.path.join(work, "native-bin"), ignore_errors=True)
        if swap_patches(src, applied, old[same:], new[same:]):
            return
    print("preparing the source")
    for d in ("src", "build-native", "build-armv7", "native-bin", "stage"):
        shutil.rmtree(os.path.join(work, d), ignore_errors=True)
    if not os.path.isfile(MESA_TARBALL):
        os.makedirs(os.path.dirname(MESA_TARBALL), exist_ok=True)
        urllib.request.urlretrieve(MESA_URL, MESA_TARBALL + ".part")
        os.replace(MESA_TARBALL + ".part", MESA_TARBALL)
    if hashlib.sha512(open(MESA_TARBALL, "rb").read()).hexdigest() != MESA_SHA512:
        sys.exit(f"{MESA_TARBALL}: sha512 mismatch")
    with tarfile.open(MESA_TARBALL) as t:
        t.extractall(work, filter="data")
    os.rename(os.path.join(work, f"mesa-{MESA_VERSION}"), src)
    os.mkdir(applied)
    if not swap_patches(src, applied, [], new):
        sys.exit("a patch does not apply to the release")


def configured(build_dir):
    """whether meson set the build directory up: a failed meson setup leaves the directory without its core
    data, and a rerun that took it for set up stopped on the missing meson-info"""
    return os.path.isfile(os.path.join(build_dir, "meson-private", "coredata.dat"))


def seed_subprojects():
    """The build root has no network, so meson cannot download a subproject's source (wayland-protocols when the
    sysroot's is too old) into a fresh worktree: take each missing tarball from another tree beside the --tree that
    has it, when its sha256 is the one the wrap file names."""
    cache = os.path.join(TREE, "subprojects", "packagecache")
    for wrap in sorted(glob.glob(os.path.join(TREE, "subprojects", "*.wrap"))):
        keys = {k.strip(): v.strip() for k, v in (line.split("=", 1) for line in open(wrap) if "=" in line)}
        name = keys.get("source_filename")
        want = keys.get("source_hash")
        if not name or not want or os.path.isfile(os.path.join(cache, name)):
            continue
        for other in sorted(glob.glob(os.path.join(os.path.dirname(TREE), "*", "subprojects", "packagecache", name))):
            if hashlib.sha256(open(other, "rb").read()).hexdigest() == want:
                os.makedirs(cache, exist_ok=True)
                shutil.copy(other, cache)
                print(f"subproject source {name} from {os.path.dirname(os.path.dirname(os.path.dirname(other)))}")
                break


def tree_state():
    """the --tree's HEAD and its files with uncommitted changes"""
    head = subprocess.run(["git", "-C", TREE, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
    dirty = subprocess.run(["git", "-C", TREE, "diff", "--name-only", "HEAD"], capture_output=True,
                           text=True).stdout.split()
    return {"tree": TREE, "head": head, "dirty": dirty}


def sync_tree_mtimes(work):
    """A work directory that built one tree, or one commit, and now builds another sees it at the same /work/src:
    a file that differs but is older than the objects built before is not compiled again (2026-12-04: the default's
    libgallium stayed the build of the tree before, without the Zink change of the new one). So the files that differ
    from what was built last (the commits' difference and both sides' uncommitted changes) are touched; if the commit
    built last is not in this tree, the objects are cleaned instead."""
    record = os.path.join(work, "built-from.json")
    now = tree_state()
    if not os.path.isfile(record):
        return
    last = json.load(open(record))
    if last == now:
        return
    known = subprocess.run(["git", "-C", TREE, "cat-file", "-e", last["head"] + "^{commit}"],
                           stderr=subprocess.DEVNULL).returncode == 0
    if not known:
        print(f"the work directory last built {last['head'][:11]} of {last['tree']}, which this tree lacks: "
              "cleaning its objects")
        for d in ("build-native", "build-armv7"):
            if configured(os.path.join(work, d)):
                in_env(f"samu -C /work/{d} -t clean > /dev/null")
        return
    changed = subprocess.run(["git", "-C", TREE, "diff", "--name-only", last["head"], now["head"]],
                             capture_output=True, text=True).stdout.split()
    files = sorted({f for f in changed + last["dirty"] + now["dirty"] if os.path.exists(os.path.join(TREE, f))})
    print(f"the work directory last built {last['head'][:11]} of {last['tree']}: touching the {len(files)} "
          "files that differ")
    for f in files:
        os.utime(os.path.join(TREE, f))


def build():
    work = WORK
    jobs = JOBS or os.cpu_count() or 2
    if TREE:
        sync_tree_mtimes(work)
        seed_subprojects()
    if not all(os.path.isfile(os.path.join(work, "native-bin", os.path.basename(t))) for t in NATIVE_TOOLS):
        print("building mesa_clc for the PC")
        if not configured(os.path.join(work, "build-native")):
            in_env(f"rm -rf /work/build-native && cd /work/src && "
                   f"meson setup /work/build-native {NATIVE_OPTIONS} > /work/native-setup.log")
        in_env(f"samu -C /work/build-native -j{jobs} {' '.join(NATIVE_TOOLS)} && mkdir -p /work/native-bin && "
               f"cp {' '.join('/work/build-native/' + t for t in NATIVE_TOOLS)} /work/native-bin/")
    print("building the driver for armv7")
    ndebug = "true" if RELEASE else "false"
    if not configured(os.path.join(work, "build-armv7")):
        cross = CROSS_FILE
        if UNWIND:
            cross = cross.replace("'-mfloat-abi=hard']", "'-mfloat-abi=hard', '-gline-tables-only']")
            cross = cross.replace("_link_args = ['-fuse-ld=lld']", "_link_args = ['-fuse-ld=lld', '-Wl,--no-rosegment']")
        open(os.path.join(work, "armv7.cross"), "w").write(cross)
        options = CROSS_OPTIONS.replace("--prefix=/opt/mesa-pvr", f"--prefix={PREFIX}")
        options = options.replace("-Db_ndebug=false", f"-Db_ndebug={ndebug}")
        if SHIM:
            options += " -Dtools=drm-shim"
        in_env(f"rm -rf /work/build-armv7 && cd /work/src && "
               f"meson setup /work/build-armv7 --cross-file /work/armv7.cross {options} > /work/armv7-setup.log")
    else:
        # a work directory copied from another one keeps that one's prefix, and the install would go there
        info = os.path.join(work, "build-armv7", "meson-info", "intro-buildoptions.json")
        opts = {o["name"]: o["value"] for o in json.load(open(info))}
        if UNWIND != ("-gline-tables-only" in opts["c_args"]):
            sys.exit(f"the build directory of {PREFIX} was set up {'without' if UNWIND else 'with'} --unwind: "
                     "use another prefix")
        # directories set up with --unwind before its link option was added
        if UNWIND and "-Wl,--no-rosegment" not in opts["c_link_args"]:
            print("the build directory links with a read-only segment of its own: changing it")
            link_args = "\"['-fuse-ld=lld', '-Wl,--no-rosegment']\""
            in_env(f"meson configure /work/build-armv7 -Dc_link_args={link_args} -Dcpp_link_args={link_args} "
                   "> /work/armv7-reconfigure.log")
        if opts["prefix"] != PREFIX:
            print(f"the build directory was set up for {opts['prefix']}: changing it to {PREFIX}")
            in_env(f"meson configure /work/build-armv7 --prefix={PREFIX} > /work/armv7-reconfigure.log")
        if str(opts["b_ndebug"]).lower() != ndebug:
            print(f"the build directory has b_ndebug={opts['b_ndebug']}: changing it to {ndebug}")
            in_env(f"meson configure /work/build-armv7 -Db_ndebug={ndebug} > /work/armv7-reconfigure.log")
        # directories set up before the Wayland and X11 platforms, GLX and OpenGL ES 1 were added to COMMON
        for name in ("platforms", "egl-native-platform", "glx", "gles1"):
            want = COMMON.split(f"-D{name}=")[1].split()[0]
            have = ",".join(opts[name]) if isinstance(opts[name], list) else str(opts[name])
            if have != want:
                print(f"the build directory has {name}={have}: changing it to {want}")
                in_env(f"meson configure /work/build-armv7 -D{name}={want} > /work/armv7-reconfigure.log")
        # --shim on a directory set up without it; the shim stays once added
        if SHIM and "drm-shim" not in opts["tools"]:
            print("the build directory has no drm-shim: adding it")
            in_env("meson configure /work/build-armv7 -Dtools=drm-shim > /work/armv7-reconfigure.log")
    in_env(f"samu -C /work/build-armv7 -j{jobs} && rm -rf /work/stage && "
           "DESTDIR=/work/stage samu -C /work/build-armv7 install > /work/armv7-install.log")
    if TREE:
        json.dump(tree_state(), open(os.path.join(work, "built-from.json"), "w"))


def install():
    stage = os.path.join(WORK, "stage", PREFIX.lstrip("/"))
    name = os.path.basename(PREFIX)
    buf = io.BytesIO()
    def root_owned(info):
        info.uid = info.gid = 0
        info.uname = info.gname = "root"
        return info

    with tarfile.open(fileobj=buf, mode="w:gz") as t:
        t.add(stage, arcname=name, filter=root_owned)
    data = buf.getvalue()
    # the driver in use keeps its previous build; any other prefix is a test build and keeps none (the root is small)
    keep_old = (f"{{ [ ! -e {PREFIX}.old ] || {{ rm -rf {PREFIX}-prev && mv {PREFIX}.old {PREFIX}-prev && "
                f"echo the previous build is {PREFIX}-prev; }}; }} && " if PREFIX == DEFAULT else f"rm -rf {PREFIX}.old && ")
    p = Phone()
    print(f"installing on the phone ({len(data) >> 10} KiB)")
    if not p.upload_verified(data, f"/root/{name}-x.tar.gz"):
        sys.exit("upload failed")
    out, code = p.run(f"rm -rf {PREFIX}.new && mkdir -p {PREFIX}.new && "
                      f"tar -xzf /root/{name}-x.tar.gz -C {PREFIX}.new && rm /root/{name}-x.tar.gz && "
                      f"rm -rf {PREFIX}.old && {{ [ ! -e {PREFIX} ] || mv {PREFIX} {PREFIX}.old; }} && "
                      f"mv {PREFIX}.new/{name} {PREFIX} && rm -rf {PREFIX}.new && " + keep_old +
                      f"cat {PREFIX}/share/vulkan/icd.d/*.json && ls -la {PREFIX}/lib/", 300)
    print(out.strip())
    if code:
        sys.exit("install failed")


def main():
    global WORK, TREE, PREFIX, RELEASE, SHIM, JOBS, UNWIND
    # a real parser: an option it did not know used to start a default build and install
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tree", help="a Mesa git tree to build as it is (default prefix /opt/mesa-main)")
    ap.add_argument("--prefix", help="the directory on the phone (default /opt/mesa-pvr-26.2.4 for the release, "
                                     "/opt/mesa-main for --tree); /opt/mesa-pvr is the driver in use")
    ap.add_argument("--clean", action="store_true", help="fresh source and build directories first")
    ap.add_argument("--no-install", action="store_true", help="build only")
    ap.add_argument("--release", action="store_true",
                    help="without assertions (-Db_ndebug=true), which also leaves out NIR's validation after every "
                         "pass: for daily use, not for finding driver bugs")
    ap.add_argument("--shim", action="store_true",
                    help="also build the driver's drm-shim (needs Mesa's musl fix, branch drm-shim-musl)")
    ap.add_argument("--unwind", action="store_true",
                    help="build with line tables (-gline-tables-only), whose call frame information (.debug_frame) "
                         "perf's call chains need (perf record --call-graph dwarf): clang for ARM puts no .eh_frame "
                         "into C code, and libdw reads .debug_frame only from a file with DWARF; and link without "
                         "lld's separate read-only segment (--no-rosegment), whose offset perf's unwinding gets wrong "
                         "(q690: a clang binary unwinds with it only); a build directory is set up with or without it")
    ap.add_argument("--jobs", type=int,
                    help="parallel compile jobs (default: one per CPU); fewer when the PC is short of memory: on "
                         "2026-11-07 a build with four had clang killed for memory once and hung the 8 GB PC the "
                         "next time")
    args = ap.parse_args()
    JOBS = args.jobs
    if not shutil.which("bwrap"):
        sys.exit("bwrap (bubblewrap) is needed")
    if args.tree:
        TREE = os.path.abspath(args.tree)
        PREFIX = "/opt/mesa-main"
    if args.prefix:
        PREFIX = args.prefix
    RELEASE = args.release
    SHIM = args.shim
    UNWIND = args.unwind
    if TREE:          # the release always builds in work/, whatever its prefix (meson configure changes it)
        WORK = os.path.join(X, "work-" + os.path.basename(PREFIX))
    setup_env()
    os.makedirs(WORK, exist_ok=True)
    prepare_source(args.clean)
    build()
    if not args.no_install:
        install()


if __name__ == "__main__":
    main()
