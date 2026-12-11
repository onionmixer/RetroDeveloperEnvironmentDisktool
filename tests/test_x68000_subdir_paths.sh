#!/usr/bin/env bash
# X68000 Human68k: file paths inside subdirectories (add / extract / delete /
# mkdir / validate).
#
# Before the fix: fileExists, writeFile and deleteFile looked at the root only.
# `add d.xdf A.TXT SUB/A.TXT` reported success but stored a root entry named
# "SUB/A.TXT" (and validate called the disk Valid); files in subdirectories
# could not be extracted or deleted ("File not found"); a parent path ending
# in a file (SUB/F.TXT/X) was taken as its directory by mkdir.
# Expected values come from tests/tools/h68_fatref.py, an independent reader
# of the raw image (no rdedisktool code), and from python.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TOOL_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
RDEDISKTOOL="${RDEDISKTOOL:-$TOOL_ROOT/build/rdedisktool}"
REAL_HUMAN="${REAL_HUMAN:-$TOOL_ROOT/../diskwork/bootdisk/x68000/HUMAN302.XDF}"
REF="$SCRIPT_DIR/tools/h68_fatref.py"
[[ -x "$RDEDISKTOOL" ]] || { echo "missing rdedisktool binary" >&2; exit 1; }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/rde_x68_subdir.XXXXXX")"
trap '[[ -n "${KEEP_WORK:-}" ]] || rm -rf "$WORK"' EXIT

CHECKS=0
pass() { CHECKS=$((CHECKS + 1)); }
fail() { echo "FAIL: $*" >&2; exit 1; }
# run a command in this shell (not a subshell, so fail() really stops the
# test); RC = its exit status; a crash (signal) always fails
run() {
  set +e
  "$@" >"$WORK/out.log" 2>&1
  RC=$?
  set -e
  [[ $RC -lt 128 ]] || { cat "$WORK/out.log" >&2; fail "crashed (rc=$RC): $*"; }
}
ok() { run "$@"; [[ $RC == 0 ]] || { cat "$WORK/out.log" >&2; fail "expected success: $*"; }; }
refuse() { run "$@"; [[ $RC == 1 ]] || { cat "$WORK/out.log" >&2; fail "expected exit 1: $*"; }; }
ref() { python3 -I "$REF" "$@"; }
# directory listing into a file first: a reader error stops the test
# (set -e) instead of looking like "entry absent"
lsdir() { ref ls "$1" "${2:-}" >"$WORK/ls.txt"; }
count_in() { lsdir "$1" "${2:-}"; grep -cE "$3" "$WORK/ls.txt" || true; }
sha() { sha256sum "$1" | cut -d' ' -f1; }
# file of N pseudo-random bytes (seeded by name)
mkdata() { python3 -I -c 'import random,sys; r = random.Random(sys.argv[2]); open(sys.argv[1], "wb").write(bytes(r.randrange(256) for _ in range(int(sys.argv[3]))))' "$1" "$(basename "$1")" "$2"; }
free_clusters() {
  python3 -I -c 'import sys
sys.path.insert(0, sys.argv[1])
import h68_fatref as h
v = h.Volume(sys.argv[2])
print(sum(1 for n in range(2, v.clusters + 2) if v.fat_entry(n) == 0))' "$SCRIPT_DIR/tools" "$1"
}
blank() { ok "$RDEDISKTOOL" create "$1" -f xdf --fs human68k --force; }
consistent() { ref check "$1" >"$WORK/check.log" || { cat "$WORK/check.log" >&2; fail "FAT/directory inconsistent: $1"; }; }

# --- (1) extract from a subdirectory of the real boot disk (read only)
if [[ -f "$REAL_HUMAN" ]]; then
  cp "$REAL_HUMAN" "$WORK/h.xdf"
  ref cat "$WORK/h.xdf" SYS/RSDRV.SYS >"$WORK/rsdrv.ref"
  [[ $(stat -c %s "$WORK/rsdrv.ref") == 4064 ]] || fail "reference RSDRV.SYS size"
  for p in SYS/RSDRV.SYS 'SYS\RSDRV.SYS' /SYS/RSDRV.SYS sys/rsdrv.sys; do
    rm -f "$WORK/rsdrv.out"
    ok "$RDEDISKTOOL" extract "$WORK/h.xdf" "$p" "$WORK/rsdrv.out"
    cmp -s "$WORK/rsdrv.out" "$WORK/rsdrv.ref" || fail "extract $p bytes"; pass
  done
  # no false path-separator warning on a real disk (Shift_JIS names included)
  run "$RDEDISKTOOL" validate "$WORK/h.xdf"; cp "$WORK/out.log" "$WORK/val.log"
  [[ $RC == 0 ]] || { cat "$WORK/val.log" >&2; fail "validate HUMAN302 exit $RC"; }
  ! grep -q "path separator" "$WORK/val.log" || { cat "$WORK/val.log" >&2; fail "false name warning on HUMAN302"; }; pass
  cmp -s "$WORK/h.xdf" "$REAL_HUMAN" || fail "read-only commands changed the boot disk copy"; pass
else
  echo "SKIP (1): $REAL_HUMAN not found" >&2
fi

# --- (2) add into a subdirectory: entry inside SUB, nothing new in root
D="$WORK/d.xdf"
blank "$D"
ok "$RDEDISKTOOL" mkdir "$D" SUB
mkdata "$WORK/a.bin" 2500
FREE0=$(free_clusters "$D")
ok "$RDEDISKTOOL" add "$D" "$WORK/a.bin" SUB/A.TXT
ref cat "$D" SUB/A.TXT | cmp -s - "$WORK/a.bin" || fail "SUB/A.TXT bytes"; pass
lsdir "$D"; [[ $(wc -l <"$WORK/ls.txt") == 1 ]] || { cat "$WORK/ls.txt" >&2; fail "root should hold only SUB"; }; pass
[[ $(free_clusters "$D") == $(python3 -c 'print('"$FREE0"' - 3)') ]] || fail "2500 B should take 3 clusters"; pass
consistent "$D"; pass
# the tool sees it too: exists (add refuses without --force), extracts
refuse "$RDEDISKTOOL" add "$D" "$WORK/a.bin" SUB/A.TXT
grep -q "File already exists" "$WORK/out.log" || fail "existing subdir file not detected"; pass
ok "$RDEDISKTOOL" extract "$D" 'SUB\A.TXT' "$WORK/a.out"
cmp -s "$WORK/a.out" "$WORK/a.bin" || fail "extract SUB\\A.TXT"; pass
# overwrite in the subdirectory with --force
mkdata "$WORK/a2.bin" 700
ok "$RDEDISKTOOL" add -f "$D" "$WORK/a2.bin" SUB/A.TXT
ref cat "$D" SUB/A.TXT | cmp -s - "$WORK/a2.bin" || fail "overwrite bytes"; pass
[[ $(count_in "$D" SUB '^A\.TXT ') == 1 ]] || fail "overwrite left two entries"; pass
[[ $(free_clusters "$D") == $(python3 -c 'print('"$FREE0"' - 1)') ]] || fail "overwrite leaked clusters"; pass
consistent "$D"; pass
# nested: SUB/INNER/B.DAT
ok "$RDEDISKTOOL" mkdir "$D" SUB/INNER
mkdata "$WORK/b.bin" 1024
ok "$RDEDISKTOOL" add "$D" "$WORK/b.bin" /SUB/INNER/B.DAT
ref cat "$D" SUB/INNER/B.DAT | cmp -s - "$WORK/b.bin" || fail "nested bytes"; pass
consistent "$D"; pass

# --- (3) refused paths leave the image byte-identical
BEFORE=$(sha "$D")
refuse "$RDEDISKTOOL" add "$D" "$WORK/b.bin" NOPE/B.DAT          # missing parent
refuse "$RDEDISKTOOL" add "$D" "$WORK/b.bin" SUB/A.TXT/X.DAT     # parent is a file
refuse "$RDEDISKTOOL" mkdir "$D" SUB/A.TXT/X                     # (mkdir used to put X in SUB)
refuse "$RDEDISKTOOL" mkdir "$D" NOPE/X
refuse "$RDEDISKTOOL" add "$D" "$WORK/b.bin" SUB/..              # "." / ".." are not names
refuse "$RDEDISKTOOL" add "$D" "$WORK/b.bin" SUB/.               # (used to add a blank-named entry)
refuse "$RDEDISKTOOL" add "$D" "$WORK/b.bin" .
refuse "$RDEDISKTOOL" mkdir "$D" SUB/.
refuse "$RDEDISKTOOL" add "$D" "$WORK/b.bin" SUB/../B.DAT
refuse "$RDEDISKTOOL" add "$D" "$WORK/b.bin" SUB/
refuse "$RDEDISKTOOL" add -f "$D" "$WORK/b.bin" SUB/INNER        # a directory has the name
refuse "$RDEDISKTOOL" extract "$D" NOPE/A.TXT "$WORK/x.out"
refuse "$RDEDISKTOOL" delete "$D" NOPE/A.TXT
refuse "$RDEDISKTOOL" delete "$D" SUB/A.TXT/X
[[ $(sha "$D") == "$BEFORE" ]] || fail "a refused command changed the image"; pass
[[ $(count_in "$D" SUB '^X ') == 0 ]] || fail "mkdir through a file created X"; pass

# --- (4) delete in a subdirectory frees its chain
FREE1=$(free_clusters "$D")
ok "$RDEDISKTOOL" delete "$D" SUB/INNER/B.DAT
ok "$RDEDISKTOOL" delete "$D" 'SUB\A.TXT'
[[ $(count_in "$D" SUB '^A\.TXT ') == 0 ]] || fail "SUB/A.TXT still listed"; pass
[[ $(count_in "$D" SUB/INNER '^B\.DAT ') == 0 ]] || fail "B.DAT still in INNER"; pass
[[ $(free_clusters "$D") == $(python3 -c 'print('"$FREE1"' + 2)') ]] || fail "delete did not free 2 clusters"; pass
consistent "$D"; pass

# --- (5) a full subdirectory grows by one cluster (1024 B = 32 entries, "." ".." + 30)
G="$WORK/g.xdf"
blank "$G"
ok "$RDEDISKTOOL" mkdir "$G" FULL
PER=$(python3 -c 'print(1024 // 32 - 2)')
[[ $PER == 30 ]] || fail "entries per cluster arithmetic"
for i in $(seq 1 $((PER + 1))); do
  mkdata "$WORK/f$i.bin" $((100 + i))
  ok "$RDEDISKTOOL" add "$G" "$WORK/f$i.bin" "FULL/F$i.DAT"
done
[[ $(ref chain "$G" FULL | wc -w) == 2 ]] || fail "FULL should span 2 clusters"; pass
[[ $(count_in "$G" FULL '^F[0-9]+\.DAT ') == $((PER + 1)) ]] || fail "not every file listed"; pass
for i in 1 $PER $((PER + 1)); do
  ref cat "$G" "FULL/F$i.DAT" | cmp -s - "$WORK/f$i.bin" || fail "F$i.DAT bytes"
done; pass
consistent "$G"; pass
# mkdir in a full directory grows it too (fill the second cluster first)
for i in $(seq $((PER + 2)) $((PER + 32))); do
  ok "$RDEDISKTOOL" add "$G" "$WORK/f1.bin" "FULL/F$i.DAT"
done
[[ $(ref chain "$G" FULL | wc -w) == 2 ]] || fail "62 entries fit 2 clusters"
ok "$RDEDISKTOOL" mkdir "$G" FULL/NEWDIR
[[ $(ref chain "$G" FULL | wc -w) == 3 ]] || fail "mkdir did not grow FULL"; pass
[[ $(count_in "$G" FULL '^NEWDIR 10 ') == 1 ]] || fail "NEWDIR missing"; pass
consistent "$G"; pass

# --- (6) no room to grow: refused, image unchanged
N="$WORK/n.xdf"
blank "$N"
ok "$RDEDISKTOOL" mkdir "$N" FULL
for i in $(seq 1 "$PER"); do
  ok "$RDEDISKTOOL" add "$N" "$WORK/f1.bin" "FULL/F$i.DAT"
done
LEFT=$(free_clusters "$N")
mkdata "$WORK/big.bin" $(( (LEFT - 1) * 1024 ))
ok "$RDEDISKTOOL" add "$N" "$WORK/big.bin" BIG.BIN
[[ $(free_clusters "$N") == 1 ]] || fail "setup: one free cluster"
BEFORE=$(sha "$N")
refuse "$RDEDISKTOOL" add "$N" "$WORK/f1.bin" FULL/LAST.DAT       # needs data + directory cluster
[[ $(sha "$N") == "$BEFORE" ]] || fail "failed grow changed the image"; pass
consistent "$N"; pass

# --- (6b) separators: repeated and mixed; a deleted slot is reused (no growth)
ok "$RDEDISKTOOL" add "$G" "$WORK/b.bin" 'FULL//NEWDIR\X.DAT'
ref cat "$G" FULL/NEWDIR/X.DAT | cmp -s - "$WORK/b.bin" || fail "FULL//NEWDIR\\X.DAT"; pass
ok "$RDEDISKTOOL" delete "$G" FULL/F5.DAT
CH=$(ref chain "$G" FULL)
ok "$RDEDISKTOOL" add "$G" "$WORK/f2.bin" FULL/REUSE.DAT
[[ $(ref chain "$G" FULL) == "$CH" ]] || fail "deleted slot not reused (directory grew)"; pass
lsdir "$G" FULL; [[ $(grep -n '^REUSE\.DAT ' "$WORK/ls.txt" | cut -d: -f1) == $(python3 -c 'print(2 + 5)') ]] || fail "REUSE.DAT not in F5's slot (after . and ..)"; pass
consistent "$G"; pass

# --- (6c) the root directory does not grow: 192 entries, then refused
T="$WORK/t.xdf"
blank "$T"
NROOT=$(python3 -I -c 'import struct,sys; print(struct.unpack_from("<H", open(sys.argv[1],"rb").read(), 0x11)[0])' "$T")
[[ $NROOT == 192 ]] || fail "root entry count $NROOT"
for i in $(seq 1 "$NROOT"); do ok "$RDEDISKTOOL" add "$T" "$WORK/f1.bin" "R$i.DAT"; done
BEFORE=$(sha "$T")
refuse "$RDEDISKTOOL" add "$T" "$WORK/f1.bin" R0.DAT
refuse "$RDEDISKTOOL" mkdir "$T" RDIR
[[ $(sha "$T") == "$BEFORE" ]] || fail "full root changed"; pass
consistent "$T"; pass

# --- (6d) failed overwrite in a subdirectory: the image file is not saved
V="$WORK/v.xdf"
blank "$V"
ok "$RDEDISKTOOL" mkdir "$V" SUB
ok "$RDEDISKTOOL" add "$V" "$WORK/a.bin" SUB/A.TXT
mkdata "$WORK/huge.bin" $(( ($(free_clusters "$V") + 4) * 1024 ))
BEFORE=$(sha "$V")
refuse "$RDEDISKTOOL" add -f "$V" "$WORK/huge.bin" SUB/A.TXT
[[ $(sha "$V") == "$BEFORE" ]] || fail "failed overwrite changed the image"; pass
ref cat "$V" SUB/A.TXT | cmp -s - "$WORK/a.bin" || fail "old SUB/A.TXT lost"; pass

# --- (7) root paths still work as before
R="$WORK/r.xdf"
blank "$R"
ok "$RDEDISKTOOL" add "$R" "$WORK/a.bin" A.TXT
ok "$RDEDISKTOOL" add "$R" "$WORK/b.bin" /B.DAT
ref cat "$R" A.TXT | cmp -s - "$WORK/a.bin" || fail "root A.TXT"; pass
ref cat "$R" B.DAT | cmp -s - "$WORK/b.bin" || fail "root /B.DAT"; pass
ok "$RDEDISKTOOL" delete "$R" A.TXT
[[ $(count_in "$R" "" '^A\.TXT ') == 0 ]] || fail "root delete"; pass
consistent "$R"; pass

# --- (8) an image from an older rdedisktool: root entry literally "SUB/A.TXT"
O="$WORK/o.xdf"
blank "$O"
ok "$RDEDISKTOOL" mkdir "$O" SUB
ok "$RDEDISKTOOL" add "$O" "$WORK/a.bin" SUB/A.TXT     # the real one, in SUB
ok "$RDEDISKTOOL" add "$O" "$WORK/b.bin" BOGUS.TXT     # becomes the old-style entry
for n in 1 2 3 4; do ok "$RDEDISKTOOL" add "$O" "$WORK/b.bin" "DUM$n.TXT"; done
# stored names (11 bytes): Shift_JIS = lead 81-9F/E0-FC + trail 40-7E/80-FC
python3 -I -c 'import struct, sys
d = bytearray(open(sys.argv[1], "rb").read())
bps, spc, res, nfat, nroot = struct.unpack_from("<HBHBH", d, 0x0B)
spf = struct.unpack_from("<H", d, 0x16)[0]
root = (res + nfat * spf) * bps
new = {b"BOGUS   TXT": b"SUB/A   TXT",          # warn: old-style path name
       b"DUM1    TXT": b"\x81/AB    TXT",       # warn: 2F is no trail byte
       b"DUM2    TXT": b"\x83\\AB    TXT",      # ok: 83 5C is one character
       b"DUM3    TXT": b".X/Y    TXT",          # warn: not a "." entry
       b"DUM4    TXT": b"A\x81\x81\\    TXT"}   # warn: 81 81 pair, then 5C alone
for i in range(root, root + nroot * 32, 32):
    k = bytes(d[i:i + 11])
    if k in new:
        d[i:i + 11] = new.pop(k)
if new:
    sys.exit("not found: %r" % list(new))
open(sys.argv[1], "wb").write(d)' "$O"
[[ $(count_in "$O" "" '^SUB/A\.TXT ') == 1 ]] || fail "setup: old-style entry"
run "$RDEDISKTOOL" validate "$O"; cp "$WORK/out.log" "$WORK/val.log"
[[ $RC == 0 ]] || { cat "$WORK/val.log" >&2; fail "a name warning must not make the disk invalid"; }
grep -q 'WARNING: Entry name contains a path separator: "SUB/A.TXT"' "$WORK/val.log" || { cat "$WORK/val.log" >&2; fail "validate did not warn"; }; pass
[[ $(grep -c 'path separator' "$WORK/val.log") == 4 ]] || { cat "$WORK/val.log" >&2; fail "want 4 name warnings (SUB/A, DUM1, DUM3, DUM4)"; }; pass
grep -q "$(printf '\x83\\\\AB')" "$WORK/val.log" && fail "warned on a Shift_JIS name"; pass
ok "$RDEDISKTOOL" extract "$O" SUB/A.TXT "$WORK/o.out"
cmp -s "$WORK/o.out" "$WORK/a.bin" || fail "extract SUB/A.TXT read the old root entry"; pass

echo "test_x68000_subdir_paths: $CHECKS checks passed"
