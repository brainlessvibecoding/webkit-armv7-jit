#!/usr/bin/env python3
"""apk-verify.py --keys-from MINIROOTFS --arch ARCH [--extract DIR] PACKAGE.apk

Checks an Alpine package the way apk does before it installs one, for rootfs/build-alpine.sh, which takes apk.static
out of such a package: tar alone checks nothing (and warns about apk's own header fields). A package of the v2 format
is three gzip streams one after the other: a signature, the control (.PKGINFO) and the data. The signature is
.SIGN.RSA.<key> (SHA-1) or .SIGN.RSA256.<key> (SHA-256) over the control stream, and .PKGINFO's datahash is the
SHA-256 of the data stream. The keys come from the minirootfs tarball, which build-alpine.sh checks by its sha256
first: usr/share/apk/keys/<key>, and only a key that usr/share/apk/keys/ARCH/ lists for the package's architecture.

With --extract, the data's files go into DIR, only after both checks passed. Exit status 0 when the package is good,
1 when a check fails (with the reason)."""
import argparse
import hashlib
import io
import os
import subprocess
import sys
import tarfile
import tempfile
import zlib


def gzip_streams(data):
    """the gzip streams of data as they are, compressed, one after the other"""
    streams = []
    while data:
        d = zlib.decompressobj(16 + zlib.MAX_WBITS)
        d.decompress(data)
        if not d.eof:
            raise ValueError("a gzip stream is cut short")
        end = len(data) - len(d.unused_data)
        streams.append(data[:end])
        data = d.unused_data
    return streams


def tar_members(stream):
    """{name: bytes} of the regular files of a gzip stream that holds a tar archive (apk leaves out its end)"""
    files = {}
    with tarfile.open(fileobj=io.BytesIO(zlib.decompress(stream, 16 + zlib.MAX_WBITS)), mode="r:") as t:
        for m in t:
            if m.isfile():
                files[m.name] = t.extractfile(m).read()
    return files


def minirootfs_key(minirootfs, arch, key):
    """the public key named key from the minirootfs tarball, if usr/share/apk/keys/arch lists it"""
    with tarfile.open(minirootfs) as t:
        names = set(t.getnames())
        if f"./usr/share/apk/keys/{arch}/{key}" not in names:
            return None
        return t.extractfile(f"./usr/share/apk/keys/{key}").read()


def check(package, minirootfs, arch):
    """the data stream of package if it passes both checks; ValueError with the reason otherwise"""
    streams = gzip_streams(open(package, "rb").read())
    if len(streams) != 3:
        raise ValueError(f"{len(streams)} gzip streams, not 3 (signature, control, data)")
    signature, control, data = streams

    sigs = {n: b for n, b in tar_members(signature).items() if n.startswith(".SIGN.RSA")}
    if len(sigs) != 1:
        raise ValueError(f"{len(sigs)} signatures, not 1")
    name, sig = sigs.popitem()
    digest, key = ("sha256", name[len(".SIGN.RSA256."):]) if name.startswith(".SIGN.RSA256.") else \
                  ("sha1", name[len(".SIGN.RSA."):])
    pem = minirootfs_key(minirootfs, arch, key)
    if pem is None:
        raise ValueError(f"signed with {key}, which the minirootfs does not list for {arch}")

    with tempfile.TemporaryDirectory() as tmp:
        paths = {}
        for n, b in (("key", pem), ("sig", sig), ("control", control)):
            paths[n] = os.path.join(tmp, n)
            open(paths[n], "wb").write(b)
        r = subprocess.run(["openssl", "dgst", f"-{digest}", "-verify", paths["key"], "-signature", paths["sig"],
                            paths["control"]], capture_output=True, text=True)
    if r.returncode:
        raise ValueError(f"the signature by {key} does not match the control stream: {r.stdout.strip()} "
                         f"{r.stderr.strip()}")

    pkginfo = tar_members(control).get(".PKGINFO")
    if pkginfo is None:
        raise ValueError("no .PKGINFO in the control stream")
    fields = dict(l.split(" = ", 1) for l in pkginfo.decode().splitlines() if " = " in l)
    if "datahash" not in fields:
        raise ValueError(".PKGINFO has no datahash")
    if hashlib.sha256(data).hexdigest() != fields["datahash"]:
        raise ValueError("the data stream's sha256 is not the datahash that .PKGINFO signs")
    return fields, data


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--keys-from", required=True, help="the minirootfs tarball, checked by its sha256 before")
    ap.add_argument("--arch", required=True, help="the package's architecture, e.g. x86_64")
    ap.add_argument("--extract", help="a directory for the data's files, only if the package is good")
    ap.add_argument("package")
    args = ap.parse_args()
    try:
        fields, data = check(args.package, args.keys_from, args.arch)
    except (ValueError, OSError, tarfile.TarError, zlib.error) as e:
        print(f"{args.package}: {e}", file=sys.stderr)
        return 1
    print(f"{args.package}: {fields.get('pkgname')} {fields.get('pkgver')}, signature and data hash good")
    if args.extract:
        os.makedirs(args.extract, exist_ok=True)
        with tarfile.open(fileobj=io.BytesIO(zlib.decompress(data, 16 + zlib.MAX_WBITS)), mode="r:") as t:
            t.extractall(args.extract, filter="data")
    return 0


if __name__ == "__main__":
    sys.exit(main())
