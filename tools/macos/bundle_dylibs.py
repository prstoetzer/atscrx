#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Make a macOS .app self-contained.

Copies every non-system dynamic library the app's executables load (found by
reading their Mach-O load commands, recursively, resolving @rpath,
@loader_path and @executable_path the way dyld does) into Contents/Frameworks,
points every reference at the copies with install_name_tool, drops library
search paths that lead outside the bundle, and signs everything ad hoc.
Then it checks, again the way dyld resolves names, that every library each
binary in the bundle needs is inside the bundle or part of macOS.

usage: bundle_dylibs.py APP [--exe REL ...] [--also LIB ...] [--search DIR ...]
                            [--no-sign] [--check-only]

  APP           the .app bundle; changed in place
  --exe REL     an executable inside APP, relative to it (repeatable; default:
                every Mach-O file in Contents/MacOS)
  --also LIB    bundle LIB too although nothing links it (a library that is
                opened with dlopen at run time); repeatable
  --search DIR  where to look for a library that cannot be found otherwise
  --no-sign     skip codesign (for testing on a machine without it)
  --check-only  only check an already bundled app

The tools can be overridden with the INSTALL_NAME_TOOL and CODESIGN
environment variables (e.g. llvm-install-name-tool for testing on Linux).
Works with the Python 3.9 that comes with the Xcode Command Line Tools.
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys

LC_REQ_DYLD = 0x80000000
LC_ID_DYLIB = 0x0D
LC_RPATH = 0x1C | LC_REQ_DYLD
# load commands that name a library, and whether a missing library is allowed
DYLIB_LOADS = {
    0x0C: False,                 # LC_LOAD_DYLIB
    0x18 | LC_REQ_DYLD: True,    # LC_LOAD_WEAK_DYLIB
    0x1F | LC_REQ_DYLD: False,   # LC_REEXPORT_DYLIB
    0x20: True,                  # LC_LAZY_LOAD_DYLIB
    0x23 | LC_REQ_DYLD: False,   # LC_LOAD_UPWARD_DYLIB
}
FRAMEWORKS_REF = "@executable_path/../Frameworks/"
SYSTEM_PREFIXES = ("/usr/lib/", "/System/", "/Library/Apple/")

INSTALL_NAME_TOOL = os.environ.get("INSTALL_NAME_TOOL", "install_name_tool")
CODESIGN = os.environ.get("CODESIGN", "codesign")


class MachO:
    """The library-related load commands of a Mach-O file (all architectures)."""

    def __init__(self):
        self.id = None
        self.deps = []      # [(install name, weak)]
        self.rpaths = []    # in order, duplicates removed

    def add_dep(self, name, weak):
        for i, (n, w) in enumerate(self.deps):
            if n == name:
                self.deps[i] = (n, w and weak)
                return
        self.deps.append((name, weak))


def _parse_slice(f, offset, m):
    f.seek(offset)
    magic = f.read(4)
    if magic in (b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe"):
        e = "<"
    elif magic in (b"\xfe\xed\xfa\xcf", b"\xfe\xed\xfa\xce"):
        e = ">"
    else:
        return False
    is64 = magic in (b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf")
    hdr = f.read(24)
    if len(hdr) < 24:
        return False
    _cpu, _sub, _filetype, ncmds, sizeofcmds, _flags = struct.unpack(e + "iiIIII", hdr)
    if is64:
        f.read(4)
    cmds = f.read(sizeofcmds)
    p = 0
    for _ in range(ncmds):
        if p + 8 > len(cmds):
            break
        cmd, size = struct.unpack_from(e + "II", cmds, p)
        if size < 8 or p + size > len(cmds):
            break
        body = cmds[p:p + size]
        if cmd in DYLIB_LOADS or cmd in (LC_ID_DYLIB, LC_RPATH):
            off = struct.unpack_from(e + "I", body, 8)[0]
            text = body[off:].split(b"\0", 1)[0].decode("utf-8", "surrogateescape")
            if cmd in DYLIB_LOADS:
                m.add_dep(text, DYLIB_LOADS[cmd])
            elif cmd == LC_ID_DYLIB:
                m.id = text
            elif text not in m.rpaths:
                m.rpaths.append(text)
        p += size
    return True


def read_macho(path):
    """MachO for a Mach-O (thin or universal) file, None for anything else"""
    try:
        with open(path, "rb") as f:
            head = f.read(8)
            if len(head) < 8:
                return None
            magic = struct.unpack(">I", head[:4])[0]
            m = MachO()
            if magic in (0xCAFEBABE, 0xCAFEBABF):
                n = struct.unpack(">I", head[4:8])[0]
                if n == 0 or n > 32:     # a Java class file shares the magic number
                    return None
                offsets = []
                for _ in range(n):
                    if magic == 0xCAFEBABF:
                        _c, _s, off, _size, _a, _r = struct.unpack(">iiQQII", f.read(32))
                    else:
                        _c, _s, off, _size, _a = struct.unpack(">iiIII", f.read(20))
                    offsets.append(off)
                for off in offsets:
                    if not _parse_slice(f, off, m):
                        return None
                return m
            return m if _parse_slice(f, 0, m) else None
    except (OSError, struct.error):
        return None


def is_system(path):
    return path.startswith(SYSTEM_PREFIXES)


def inside(path, root):
    path = os.path.normpath(path)
    return path == root or path.startswith(root + os.sep)


def run(cmd):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
    out = "\n".join(l for l in r.stdout.splitlines()
                    if "will invalidate the code signature" not in l)
    if r.returncode != 0:
        sys.exit("failed: %s\n%s" % (" ".join(cmd), out))
    return out


def expand(path, loader_dirs, exe_dir):
    """candidate paths for a name that may start with @loader_path/@executable_path"""
    if path.startswith("@loader_path"):
        return [d + path[len("@loader_path"):] for d in loader_dirs]
    if path.startswith("@executable_path"):
        return [exe_dir + path[len("@executable_path"):]]
    return [path]


def loader_dirs_of(path):
    dirs = [os.path.dirname(os.path.abspath(path))]
    real = os.path.dirname(os.path.realpath(path))
    if real not in dirs:
        dirs.append(real)
    return dirs


class Bundler:
    def __init__(self, app, exes, search):
        self.app = os.path.abspath(app)
        self.macos = os.path.join(self.app, "Contents", "MacOS")
        self.fw = os.path.join(self.app, "Contents", "Frameworks")
        self.exes = exes
        self.search = list(search) + ["/opt/homebrew/lib", "/usr/local/lib"]
        self.by_real = {}    # real path of an original library -> name in Frameworks
        self.real_of = {}    # name in Frameworks -> real path of the original
        self.found_at = {}   # name in Frameworks -> path the original was found at
        self.missing = []

    # ---- finding libraries the way dyld does
    def resolve(self, ref, loader_dirs, rpath_chain):
        """('system', None), ('file', path) or (None, None) when not found"""
        if is_system(ref):
            return "system", None
        if ref.startswith("@rpath/"):
            rest = ref[len("@rpath/"):]
            system_candidate = False
            for rp, rp_loader_dirs in rpath_chain:
                for base in expand(rp, rp_loader_dirs, self.macos):
                    cand = os.path.normpath(os.path.join(base, rest))
                    if is_system(cand):
                        # system libraries live in the dyld shared cache, not on disk
                        if os.path.exists(cand) or os.path.basename(rest).startswith("libswift"):
                            return "system", None
                        system_candidate = True
                    elif os.path.isfile(cand):
                        return "file", cand
            if system_candidate:
                return "system", None
        else:
            for cand in expand(ref, loader_dirs, self.macos):
                cand = os.path.normpath(cand)
                if is_system(cand):
                    return "system", None
                if os.path.isfile(cand):
                    return "file", cand
        for d in self.search:
            cand = os.path.join(d, os.path.basename(ref))
            if os.path.isfile(cand):
                return "file", cand
        return None, None

    def add(self, src):
        """copy a library into Frameworks once; returns its name there"""
        real = os.path.realpath(src)
        if inside(real, self.fw):
            return os.path.relpath(real, self.fw)
        if real in self.by_real:
            return self.by_real[real]
        base = os.path.basename(src)
        if "." not in base:          # the binary of a framework (e.g. Python.framework/.../Python)
            base += ".dylib"
        name, n = base, 1
        while name in self.real_of and self.real_of[name] != real:
            n += 1
            stem, ext = os.path.splitext(base)
            name = "%s-%d%s" % (stem, n, ext)
        self.by_real[real] = name
        self.real_of[name] = real
        self.found_at[name] = src
        dst = os.path.join(self.fw, name)
        shutil.copyfile(real, dst)
        os.chmod(dst, 0o755)
        return name

    # ---- the whole job
    def bundle(self, also, sign):
        os.makedirs(self.fw, exist_ok=True)
        queue = []           # (file in the bundle, where its original was, rpath chain of its loaders)
        for exe in self.exes:
            queue.append((exe, exe, []))
        for lib in also:
            if not os.path.isfile(lib):
                sys.exit("--also %s: no such file" % lib)
            name = self.add(lib)
            queue.append((os.path.join(self.fw, name), lib, []))

        edits = {}           # file -> install_name_tool arguments
        done = set()
        while queue:
            path, origin, parent_chain = queue.pop(0)
            if path in done:
                continue
            done.add(path)
            m = read_macho(path)
            if m is None:
                sys.exit("%s is not a Mach-O file" % path)
            ldirs = loader_dirs_of(origin)
            chain = [(rp, ldirs) for rp in m.rpaths] + parent_chain
            args = []
            for ref, weak in m.deps:
                kind, found = self.resolve(ref, ldirs, chain)
                if kind == "system":
                    continue
                if kind is None:
                    if not weak:
                        self.missing.append((os.path.relpath(path, self.app), ref))
                    continue
                name = self.add(found)
                new = FRAMEWORKS_REF + name
                if ref != new:
                    args += ["-change", ref, new]
                queue.append((os.path.join(self.fw, name), self.found_at.get(name, found), chain))
            is_lib = inside(path, self.fw)
            if is_lib:
                new_id = FRAMEWORKS_REF + os.path.relpath(path, self.fw)
                if m.id != new_id:
                    args += ["-id", new_id]
            # search paths outside the bundle could pull in other copies of
            # libraries; ones into the bundle that lead nowhere are clutter
            for rp in m.rpaths:
                if not self.keep_rpath(rp, path):
                    args += ["-delete_rpath", rp]
            if not is_lib and "@executable_path/../Frameworks" not in m.rpaths:
                args += ["-add_rpath", "@executable_path/../Frameworks"]
            edits[path] = args

        if self.missing:
            for who, ref in self.missing:
                print("not found: %s (needed by %s)" % (ref, who), file=sys.stderr)
            sys.exit("some libraries could not be found")

        for path, args in edits.items():
            if args:
                run([INSTALL_NAME_TOOL] + args + [path])
            # a search path listed twice needs deleting twice
            for _ in range(8):
                m = read_macho(path)
                extra = [rp for rp in m.rpaths if not self.keep_rpath(rp, path)]
                if not extra:
                    break
                run([INSTALL_NAME_TOOL, "-delete_rpath", extra[0], path])

        if sign:
            libs = sorted(os.path.join(self.fw, n) for n in os.listdir(self.fw)
                          if read_macho(os.path.join(self.fw, n)))
            for f in libs:
                run([CODESIGN, "--force", "--sign", "-", "--timestamp=none", f])
            main = self.main_executable()
            for exe in self.exes:
                if exe != main:
                    run([CODESIGN, "--force", "--sign", "-", "--timestamp=none", exe])
            run([CODESIGN, "--force", "--sign", "-", "--timestamp=none", self.app])
        n = len(os.listdir(self.fw))
        size = sum(os.path.getsize(os.path.join(self.fw, f)) for f in os.listdir(self.fw))
        print("bundled %d libraries (%.0f MB) into %s" % (n, size / 1e6, os.path.relpath(self.fw, os.getcwd())))

    def keep_rpath(self, rp, path):
        for c in expand(rp, [os.path.dirname(path)], self.macos):
            if is_system(c) or (inside(c, self.app) and os.path.isdir(c)):
                return True
        return False

    def main_executable(self):
        plist = os.path.join(self.app, "Contents", "Info.plist")
        try:
            import plistlib
            with open(plist, "rb") as f:
                name = plistlib.load(f).get("CFBundleExecutable")
            if name:
                return os.path.join(self.macos, name)
        except (OSError, ValueError):
            pass
        return self.exes[0] if self.exes else None

    # ---- checking the result
    def check(self):
        """problems that would make a binary in the bundle load something
        from outside it (or fail to load)"""
        problems = []
        files = []
        for d in (self.macos, self.fw):
            for root, _dirs, names in os.walk(d):
                for n in names:
                    p = os.path.join(root, n)
                    if not os.path.islink(p) and read_macho(p):
                        files.append(p)
        exe_rpaths = []
        for exe in self.exes:
            m = read_macho(exe)
            exe_rpaths += [(rp, [os.path.dirname(exe)]) for rp in m.rpaths]
        for p in files:
            m = read_macho(p)
            rel = os.path.relpath(p, self.app)
            chain = [(rp, [os.path.dirname(p)]) for rp in m.rpaths] + exe_rpaths
            for rp in m.rpaths:
                cands = expand(rp, [os.path.dirname(p)], self.macos)
                if not any(is_system(c) or inside(c, self.app) for c in cands):
                    problems.append("%s: search path outside the app: %s" % (rel, rp))
            for ref, weak in m.deps:
                if is_system(ref):
                    continue
                if not ref.startswith("@"):
                    problems.append("%s: links %s outside the app" % (rel, ref))
                    continue
                if ref.startswith("@rpath/"):
                    rest = ref[len("@rpath/"):]
                    cands = [os.path.normpath(os.path.join(b, rest)) for rp, ld in chain
                             for b in expand(rp, ld, self.macos)]
                else:
                    cands = [os.path.normpath(c) for c in expand(ref, [os.path.dirname(p)], self.macos)]
                ok = False
                for c in cands:
                    if inside(c, self.app) and os.path.isfile(c):
                        ok = True
                        break
                    if is_system(c) and (os.path.exists(c) or os.path.basename(c).startswith("libswift")):
                        ok = True
                        break
                    if not is_system(c) and not inside(c, self.app) and os.path.isfile(c):
                        break      # dyld would load this one, from outside the app
                if not ok and not weak:
                    problems.append("%s: %s does not resolve inside the app" % (rel, ref))
        return files, problems


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("app")
    ap.add_argument("--exe", action="append", default=[])
    ap.add_argument("--also", action="append", default=[])
    ap.add_argument("--search", action="append", default=[])
    ap.add_argument("--no-sign", action="store_true")
    ap.add_argument("--check-only", action="store_true")
    a = ap.parse_args()

    app = os.path.abspath(a.app)
    macos = os.path.join(app, "Contents", "MacOS")
    if not os.path.isdir(macos):
        sys.exit("%s does not look like an app bundle (no Contents/MacOS)" % a.app)
    if a.exe:
        exes = [os.path.join(app, e) for e in a.exe]
    else:
        exes = sorted(os.path.join(macos, n) for n in os.listdir(macos)
                      if read_macho(os.path.join(macos, n)))
    for e in exes:
        if not read_macho(e):
            sys.exit("%s is not a Mach-O executable" % e)

    b = Bundler(app, exes, a.search)
    if not a.check_only:
        b.bundle(a.also, sign=not a.no_sign)
    files, problems = b.check()
    for p in problems:
        print("problem: " + p, file=sys.stderr)
    if problems:
        sys.exit("%d problem(s): the app is not self-contained" % len(problems))
    print("checked %d binaries: every library they need is in the app or part of macOS" % len(files))


if __name__ == "__main__":
    main()
