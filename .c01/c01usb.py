"""Talking to the phone over the USB console (/dev/ttyACM*): commands and file transfer.

On the phone a shell (busybox sh in initramfs, or Alpine) sits on /dev/ttyGS0 (g_serial gadget).
"""
import base64
import fcntl
import glob
import gzip
import hashlib
import os
import re
import select
import sys
import time
import tty


class Phone:
    def __init__(self, port=None):
        path = port or next(iter(sorted(glob.glob("/dev/ttyACM*"))), None)
        if not path:
            sys.exit("no /dev/ttyACM*: the phone did not enumerate as a USB console")
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        # One client at a time, until it closes the port or exits: on 2026-10-11 the commands of a polling loop
        # went into the middle of an upload, and the phone's head -c then took everything sent as data.
        try:
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            print(f"{path} is in use by another client; waiting", file=sys.stderr)
            fcntl.flock(self.fd, fcntl.LOCK_EX)
        tty.setraw(self.fd)
        self.read(0.3)
        self.run("stty -echo; PS1=''", 3)      # no echo and no prompt: the output holds only the result

    def read(self, timeout, until=None):
        """Read until the timeout or until `until` shows up. bytearray, and search only the new tail: with
        bytes and `until in buf`, on megabytes of output every read copied and scanned the whole buffer, and
        fetching 4 MB did not finish within minutes."""
        buf, end = bytearray(), time.time() + timeout
        while time.time() < end:
            ready, _, _ = select.select([self.fd], [], [], 0.1)
            if ready:
                start = max(0, len(buf) - len(until) + 1) if until else 0
                data = os.read(self.fd, 1 << 20)
                if not data:
                    # readable with nothing to read: the port hung up (raw mode, VMIN 1, never returns 0 bytes
                    # otherwise). On 2026-12-09 the phone's console dropped and came back as another ttyACM, and a
                    # build spun here on the dead one for 40 minutes
                    raise ConnectionError(f"the USB console hung up ({len(buf)} bytes read before)")
                buf += data
                if until and buf.find(until, start) >= 0:
                    break
        return bytes(buf)

    @staticmethod
    def _marker(name):
        """A marker of its own for each command, and how to print it: the shell joins two strings, so the
        echo of the command line can't match it. With one fixed marker for all commands, the late marker of a
        command whose wait timed out was taken for the end of the next command, with the old exit code."""
        tag = os.urandom(4).hex()
        return f"__{name}_{tag}__".encode(), f'"__{name}_""{tag}__"'

    @staticmethod
    def _after_stale(text):
        """The text after the last end marker of an earlier command (one that timed out and finished
        later), so the next command's output does not start with that command's tail."""
        last = None
        for last in re.finditer(r"__END_[0-9a-f]{8}__ -?[0-9]*\n?", text):
            pass
        return text[last.end():] if last else text

    def run(self, cmd, timeout=30):
        """Run a command; return (output, code); code -1 if the end marker did not arrive in time. The command
        then goes on running in the phone's shell, and the next command runs after it."""
        marker, echo = self._marker("END")
        os.write(self.fd, f"{cmd}\necho {echo} $?\n".encode())
        text = self.read(timeout, marker).decode("utf-8", "replace").replace("\r", "")
        body, sep, tail = text.partition(marker.decode())
        words = tail.split()
        return self._after_stale(body), int(words[0]) if sep and words and words[0].lstrip("-").isdigit() else -1

    def upload(self, data, path, timeout=None):
        """Put data into the file path on the phone: as base64 text with the terminal in raw mode,
        `stty raw; head -c <base64 length> | base64 -d > path`. The lines go out after a ready marker
        that the shell prints only after stty raw (otherwise the start could be eaten by the terminal's
        normal mode and the shell's line editor). If a USB packet gets lost, head waits and unstick
        tops it up with newlines; if there is an extra one, head finishes early and the remainder goes
        to the shell, but base64 has neither shell metacharacters nor control characters, so it
        cannot run as commands. Earlier head got raw bytes, and on 2026-10-03 a race made the shell
        execute the start of the stream (empty files with garbage names appeared in /).
        Canonical mode (head -n) is no good: reception stalled as soon as the data overflowed the
        tty line buffer (4 KB).
        Returns the exit code of base64 -d (0 = success) or -1; upload_verified checks integrity (md5)."""
        enc = base64.encodebytes(data)
        ready, ready_echo = self._marker("READY")
        end, end_echo = self._marker("END")
        os.write(self.fd, f'stty raw -echo; echo {ready_echo}; head -c {len(enc)} | base64 -d > {path}; '
                          f'r=$?; stty sane -echo; echo {end_echo} $r\n'.encode())
        if ready not in self.read(15, ready):
            # the shell is busy (a command that timed out) or gone: send no data, but once it gets here head
            # would take the next commands as data, so fill head with newlines until this upload's end shows up
            self.unstick(len(enc), end)
            return -1
        # First 8 KB and a pause: until the reader (head) has started, the tty throttles input, u_serial
        # holds on to all 16 requests, and a packet that lands in the MUSB FIFO with no request queued
        # is lost (2026-10-04: whole stream at once - 0 clean transfers of 10, with the pause - 10 of 10).
        # 8 KB fits entirely into the tty buffer and the u_serial requests, so it never gets that far.
        view = memoryview(enc)
        sent = os.write(self.fd, view[:8192])
        time.sleep(0.3)
        while sent < len(enc):
            sent += os.write(self.fd, view[sent:sent + 16384])
        # after the write head finishes almost at once (the write blocks until the data has gone out over USB)
        text = self.read(timeout or 5 + len(enc) / 2e6, end)
        if end not in text:
            self.unstick(len(enc), end)
            return -1
        words = text.decode("utf-8", "replace").partition(end.decode())[2].split()
        return int(words[0]) if words and words[0].isdigit() else -1

    def upload_verified(self, data, path, piece=1 << 20, tries=5):
        """upload in pieces (1 MB each) with an md5 check and a retry per piece, then assembly and a check
        of the whole: under a continuous stream into the phone a USB packet was occasionally lost
        (MILESTONE-FIRST-BOOT.md, "USB packet loss"), and a large file in one go might never get through.
        True if everything matched."""
        parts = []
        for n, off in enumerate(range(0, len(data), piece)):
            chunk, part = data[off:off + piece], f"{path}.part{n:04d}"
            want = hashlib.md5(chunk).hexdigest()
            for _ in range(tries):
                if self.upload(chunk, part) == 0 and want in self.run(f"md5sum {part}", 30)[0]:
                    break
            else:
                self.run(f"rm -f {path}.part*", 30)
                return False
            parts.append(part)
        # the pieces by a pattern, in the order of their numbers: listed by name, some hundred of them (a file of
        # 100 MB) made a command longer than the terminal's line of 4096 bytes, which cut it
        assert len(parts) <= 10000
        out, code = self.run(f"cat {path}.part[0-9][0-9][0-9][0-9] > {path} && rm -f {path}.part* && "
                             f"md5sum {path}", 120)
        return code == 0 and hashlib.md5(data).hexdigest() in out

    def download_verified(self, src, piece=1 << 20, tries=5, progress=None):
        """read the file or block device src on the phone in pieces (1 MB each): each piece gzipped and base64'd
        on the phone and checked against the md5 of the piece there, with a retry per piece, then the whole
        against md5sum of src. The bytes, or None if src has no size, a piece never arrived intact or src changed
        under the copy. progress(done, size) is called after each piece."""
        out, code = self.run(f"blockdev --getsize64 {src} 2>/dev/null || stat -c %s {src}", 10)
        words = out.split()
        if code != 0 or not words or not words[-1].isdigit():
            return None
        size = int(words[-1])
        data = bytearray()
        for i in range((size + piece - 1) // piece):
            dd = f"dd if={src} bs={piece} skip={i} count=1 2>/dev/null"
            want = self.run(f"{dd} | md5sum", 30)[0].split()
            for _ in range(tries):
                out, code = self.run(f"{dd} | gzip | base64", 60)
                try:
                    chunk = gzip.decompress(base64.b64decode("".join(out.split())))
                except (ValueError, OSError, EOFError):
                    continue
                if code == 0 and want and hashlib.md5(chunk).hexdigest() == want[0]:
                    break
            else:
                return None
            data += chunk
            if progress:
                progress(len(data), size)
        out, _ = self.run(f"md5sum < {src}", 120)
        if len(data) != size or not out.split() or hashlib.md5(data).hexdigest() != out.split()[0]:
            return None
        return bytes(data)

    def install_verified(self, data, path, backup=None, stage="/root/c01-incoming"):
        """Put data into the file path on the phone whole or not at all: upload it into stage (outside the
        target's directory, so no part file is ever left beside the target: nothing but modules may lie in
        /lib/modules), check it, keep the file it replaces as backup unless that exists already (the first copy
        is the one that worked), and rename it into place with the replaced file's mode (an init script stays
        executable). True if path holds data now."""
        staged = f"{stage}/{os.path.basename(path)}.{os.urandom(4).hex()}"
        self.run(f"mkdir -p {stage}", 10)
        if not self.upload_verified(data, staged):
            return False
        cmd = (f"mkdir -p {os.path.dirname(path)}"
               f" && {{ [ ! -e {path} ] || chmod \"$(stat -c %a {path})\" {staged}; }}")
        if backup:
            cmd += (f" && mkdir -p {os.path.dirname(backup)}"
                    f" && {{ [ ! -e {path} ] || [ -e {backup} ] || cp -p {path} {backup}; }}")
        out, code = self.run(f"{cmd} && mv {staged} {path} && md5sum {path}", 120)
        if code != 0:
            self.run(f"rm -f {staged}", 10)
        return code == 0 and hashlib.md5(data).hexdigest() in out

    def apk_modified(self):
        """The files of the phone's packages (paths without the leading /) that are not as apk installed them:
        a tool that keeps Alpine's file before it puts its own in place keeps it again when an apk upgrade has
        put Alpine's back, and puts back only what is still its own. apk audit reads every file (about 20 s)."""
        out, code = self.run("apk audit --system", 120)
        lines = [line for line in out.splitlines() if line.strip()]
        if code or any(not re.match(r"[A-Z] \S", line) for line in lines):
            raise RuntimeError(f"apk audit failed:\n{out}")
        return {line[2:] for line in lines}

    def apk_pristine(self, paths):
        """Which of the absolute paths are still as apk installed them. Every path must be a file of a package:
        for any other file apk could not tell whether Alpine's had come back, so RuntimeError."""
        out, code = self.run("apk info --who-owns " + " ".join(paths), 60)
        owned = {line.split(" is owned by ")[0] for line in out.splitlines() if " is owned by " in line}
        if code or set(paths) - owned:
            raise RuntimeError(f"not files of a package: {' '.join(sorted(set(paths) - owned))}\n{out}")
        modified = self.apk_modified()
        return {path for path in paths if path[1:] not in modified}

    def keep_alpine(self, pairs):
        """Keep Alpine's file before ours replaces it, for each (path, backup): a file still as apk installed it
        is copied again, as an apk upgrade may have put a newer one there since the last copy; a file already
        changed keeps the copy made before. RuntimeError when a changed file has no copy: ours would be all
        that is left."""
        pristine = self.apk_pristine([path for path, _ in pairs])
        for path, backup in pairs:
            if path in pristine:
                out, code = self.run(f"mkdir -p {os.path.dirname(backup)} && cp -p {path} {backup}", 60)
                if code:
                    raise RuntimeError(f"could not keep {path} as {backup}:\n{out}")
            elif self.run(f"test -e {backup}", 10)[1]:
                raise RuntimeError(f"{path} is no longer Alpine's and {backup} does not exist")

    def restore_alpine(self, pairs):
        """Put the kept file back for each (path, backup) whose path is ours now, renamed into place; a path as
        apk installed it is left alone (an apk upgrade put a newer Alpine's there). The paths put back."""
        pristine = self.apk_pristine([path for path, _ in pairs])
        back = []
        for path, backup in pairs:
            if path in pristine:
                print(f"{path}: as Alpine installed it")
                continue
            out, code = self.run(f"cp -p {backup} {path}.new && mv {path}.new {path}", 60)
            if code:
                raise RuntimeError(f"could not put {backup} back as {path}:\n{out}")
            back.append(path)
        return back

    def unstick(self, limit, end):
        """head got too few bytes and is waiting: top it up with newlines until the upload's end marker
        arrives (base64 -d skips them, the shell swallows the surplus as empty commands). True if the shell
        is free again."""
        sent, seen = 0, b""
        while sent <= limit:
            sent += os.write(self.fd, b"\n" * 4096)
            seen = seen[-len(end):] + self.read(0.05, end)      # the marker may come split over two reads
            if end in seen:
                return True
        return False


class SpikePhone(Phone):
    """Phone for the modem bring-up tools that load the CP's memory, write its registers or start it themselves
    (modem-start.py, modem-boot.py and the others that import it). They predate sprd_pubcp, which runs the CP
    now, and beside it they would race the driver and the modem, so they refuse while sprd_pubcp or sprd_sipc
    is loaded (the tools review's S12, 2026-11-23)."""

    def __init__(self, port=None):
        super().__init__(port)
        self.refuse_beside_modem_driver()

    def refuse_beside_modem_driver(self):
        out, code = self.run("lsmod | grep -E '^(sprd_pubcp|sprd_sipc) ' | cut -d' ' -f1", 30)
        if code == -1:
            sys.exit("lsmod did not answer: not starting a tool that writes the CP's memory")
        loaded = out.split()
        if loaded:
            sys.exit(f"{' and '.join(loaded)} loaded: this tool writes the CP's memory and registers itself and "
                     "must not run beside the driver (unload it first, or use modem-at.py through the driver)")
