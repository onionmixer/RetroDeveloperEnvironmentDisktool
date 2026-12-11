#!/usr/bin/env python3
"""Independent Human68k (FAT12) reader for rdedisktool tests.

Reads a raw .xdf image (logical sector n at byte n * bytes_per_sector) from
its own BPB, FAT and directories. It shares no code with rdedisktool, so its
answers can be used as expected values.

  h68_fatref.py ls    IMG [DIR]    entries of DIR (root when omitted): one
                                   line "NAME ATTR CLUSTER SIZE" per entry
  h68_fatref.py raw   IMG [DIR]    same, but NAME is the 11 stored bytes in hex
  h68_fatref.py cat   IMG PATH     file bytes to stdout
  h68_fatref.py chain IMG PATH     cluster chain of a file or directory
  h68_fatref.py check IMG [--fat1-only]
                                   FAT consistency: "OK used=N" or problems
                                   (cross-links, orphans, size vs chain, chains
                                   without an end mark, "."/".." entries, FAT
                                   copies equal). --fat1-only skips the copy
                                   comparison: real disks may leave FAT 2 unused
                                   (HUMAN302.XDF: FAT 2 holds only the media bytes)
Paths use '/' between components; names are compared as stored 8.3 names
(upper case, blank padded).
"""
import struct
import sys

EOC_MIN = 0xFF8
RESERVED_MIN = 0xFF0


class Volume:
    def __init__(self, path):
        self.d = open(path, "rb").read()
        (self.bps, self.spc, self.res, self.nfat, self.root_entries,
         total) = struct.unpack_from("<HBHBHH", self.d, 0x0B)
        self.spf = struct.unpack_from("<H", self.d, 0x16)[0]
        self.total = min(total, len(self.d) // self.bps)
        self.root_sector = self.res + self.nfat * self.spf
        self.root_sectors = (self.root_entries * 32 + self.bps - 1) // self.bps
        self.first_data = self.root_sector + self.root_sectors
        self.clusters = (self.total - self.first_data) // self.spc
        self.fat = self.d[self.res * self.bps:(self.res + self.spf) * self.bps]

    def fat_entry(self, n):
        o = n * 3 // 2
        v = self.fat[o] | self.fat[o + 1] << 8
        return v >> 4 if n & 1 else v & 0xFFF

    def chain(self, start):
        out = []
        n = start
        while 2 <= n < RESERVED_MIN:
            if n in out or len(out) > self.clusters:
                raise ValueError("looped chain at %d" % start)
            if n >= self.clusters + 2:
                raise ValueError("cluster %d outside the volume" % n)
            out.append(n)
            n = self.fat_entry(n)
        if out and n < EOC_MIN:
            raise ValueError("chain from %d ends with %03X, not an end mark" % (start, n))
        return out

    def cluster_bytes(self, n):
        off = (self.first_data + (n - 2) * self.spc) * self.bps
        return self.d[off:off + self.spc * self.bps]

    def dir_bytes(self, cluster):
        if cluster == 0:
            off = self.root_sector * self.bps
            return self.d[off:off + self.root_entries * 32]
        return b"".join(self.cluster_bytes(c) for c in self.chain(cluster))

    def entries(self, cluster):
        """Live entries of a directory: (raw11, attr, cluster, size)."""
        raw = self.dir_bytes(cluster)
        out = []
        for i in range(0, len(raw), 32):
            e = raw[i:i + 32]
            if e[0] == 0x00:
                break  # FAT: no entries after the first never-used slot
            if e[0] == 0xE5:
                continue
            attr = e[11]
            if attr & 0x08:
                continue  # volume label
            start, size = struct.unpack_from("<HI", e, 26)
            out.append((e[:11], attr, start, size))
        return out


def stored_name(component):
    """8.3 form of one path component, as Human68k stores it."""
    base, dot, ext = component.rpartition(".")
    if not dot:
        base, ext = component, ""
    return (base.upper()[:8].ljust(8) + ext.upper()[:3].ljust(3)).encode("latin-1")


def display(raw11):
    name = raw11[:8].decode("latin-1").rstrip()
    ext = raw11[8:].decode("latin-1").rstrip()
    return name + ("." + ext if ext else "")


def lookup(vol, path):
    """(attr, cluster, size) of the entry at path; root = (0x10, 0, 0)."""
    parts = [p for p in path.split("/") if p]
    attr, cluster, size = 0x10, 0, 0
    for p in parts:
        if not attr & 0x10:
            raise FileNotFoundError(path)
        want = stored_name(p)
        for raw, a, c, s in vol.entries(cluster):
            if raw == want:
                attr, cluster, size = a, c, s
                break
        else:
            raise FileNotFoundError(path)
    return attr, cluster, size


def cmd_ls(vol, path, raw_names):
    attr, cluster, _ = lookup(vol, path)
    if not attr & 0x10:
        raise NotADirectoryError(path)
    for raw, a, c, s in vol.entries(cluster):
        name = raw.hex() if raw_names else display(raw)
        print("%s %02X %d %d" % (name, a, c, s))


def cmd_cat(vol, path):
    attr, cluster, size = lookup(vol, path)
    if attr & 0x10:
        raise IsADirectoryError(path)
    data = b"".join(vol.cluster_bytes(c) for c in vol.chain(cluster)) if cluster else b""
    if len(data) < size:
        raise ValueError("chain shorter than size")
    sys.stdout.buffer.write(data[:size])


def cmd_check(vol, fat1_only=False):
    owner = {}
    problems = []

    def claim(start, who):
        for c in vol.chain(start):
            if c in owner:
                problems.append("cross-link cluster %d: %s and %s" % (c, owner[c], who))
            owner[c] = who

    def walk(cluster, path, seen, parent):
        ents = vol.entries(cluster)
        if cluster:
            dots = [(raw, c) for raw, a, c, s in ents[:2]]
            if dots != [(b".          ", cluster), (b"..         ", parent)]:
                problems.append("%s: '.'/'..' are %r, want clusters %d/%d"
                                % (path, dots, cluster, parent))
            ents = ents[2:]
        for raw, a, c, s in ents:
            name = display(raw)
            who = path + "/" + name
            if a & 0x10:
                if c < 2 or c in seen:
                    problems.append("bad directory cluster %d: %s" % (c, who))
                    continue
                claim(c, who)
                walk(c, who, seen | {c}, cluster)
            else:
                if c:
                    claim(c, who)
                    need = max(1, -(-s // (vol.spc * vol.bps)))
                    have = len(vol.chain(c))
                    if have != need:
                        problems.append("%s: size %d needs %d clusters, chain has %d"
                                        % (who, s, need, have))
                elif s:
                    problems.append("%s: size %d without clusters" % (who, s))

    fat_bytes = vol.spf * vol.bps
    for k in range(1, 1 if fat1_only else vol.nfat):
        off = (vol.res + k * vol.spf) * vol.bps
        if vol.d[off:off + fat_bytes] != vol.fat:
            problems.append("FAT copy %d differs from FAT 1" % (k + 1))
    walk(0, "", frozenset(), 0)
    used = [n for n in range(2, vol.clusters + 2) if vol.fat_entry(n) != 0]
    for n in used:
        if n not in owner and vol.fat_entry(n) != 0xFF7:
            problems.append("orphan cluster %d" % n)
    if problems:
        print("\n".join(problems))
        return 1
    print("OK used=%d" % len(used))
    return 0


def main(argv):
    if len(argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    cmd, vol = argv[1], Volume(argv[2])
    arg = argv[3] if len(argv) > 3 else ""
    try:
        if cmd == "ls":
            cmd_ls(vol, arg, False)
        elif cmd == "raw":
            cmd_ls(vol, arg, True)
        elif cmd == "cat":
            cmd_cat(vol, arg)
        elif cmd == "chain":
            print(" ".join(str(c) for c in vol.chain(lookup(vol, arg)[1])))
        elif cmd == "check":
            return cmd_check(vol, arg == "--fat1-only")
        else:
            print("unknown command " + cmd, file=sys.stderr)
            return 2
    except (FileNotFoundError, NotADirectoryError, IsADirectoryError) as e:
        print("not found: %s" % e, file=sys.stderr)
        return 3
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
