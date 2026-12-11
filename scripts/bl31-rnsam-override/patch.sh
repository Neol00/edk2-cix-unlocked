#!/bin/bash
# Patch bl31 inside bootloader2.img so non-secure firmware/OS may program the
# CI-700 RN-SAM non-hashed regions (por_rnsam_secure_register_groups_override.mem_range).
# Needed for an x8 PCIe window > 16 GB at 0x20_00000000 (see ../sky1_x8_highwin.py).
#
#   patch.sh <bootloader2.img in> <bootloader2.img out> <private key b8467c36... (PEM)>
#
# Only bl31 (soc-fw) and its content certificate change; the content cert keeps
# its exact length (new SHA-256 of bl31, new RSA-PSS/SHA-256/salt-32 signature by
# the same key that signed the original).  Refuses to run on any other bl31.
set -euo pipefail
IN=$1; OUT=$2; KEY=$3
HERE=$(cd "$(dirname "$0")" && pwd)
FIPTOOL=$HERE/../../edk2-non-osi/Platform/CIX/Sky1/PackageTool/AARCH64/fiptool
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
ORIG_BL31=7d5908fc7efb3abb343f0ec14c674af478fb46707f22aec6fcf1e2d4d4ee4fda

"$FIPTOOL" unpack -f -o "$W" "$IN" >/dev/null
[ "$(sha256sum < "$W/soc-fw.bin" | cut -d' ' -f1)" = $ORIG_BL31 ] || { echo "bl31 is not the known Beta_2.0.3 build; not patching"; exit 1; }

# key must be the one that signed the cert
openssl x509 -inform DER -in "$W/soc-fw-cert.bin" -noout -pubkey > "$W/pub.pem"
[ "$(openssl rsa -in "$KEY" -pubout 2>/dev/null)" = "$(cat "$W/pub.pem")" ] || { echo "key does not match the bl31 certificate key"; exit 1; }

as -o "$W/cave.o" "$HERE/cave.S"
ld -Ttext=0x80212c08 -e cave -o "$W/cave.elf" "$W/cave.o"
objcopy -O binary -j .text "$W/cave.elf" "$W/cave.bin"

python3 -I - "$W/soc-fw.bin" "$W/cave.bin" <<'PY'
import struct, sys
p, c = sys.argv[1], sys.argv[2]
d = bytearray(open(p, 'rb').read()); cave = open(c, 'rb').read()
B, CAVE, QOS = 0x80200000, 0x80212c08, 0x80203d8c
off = CAVE - B
assert d[off:0x13000] == bytes(0x13000 - off) and len(cave) <= 0x13000 - off, "cave not empty"
d[off:off + len(cave)] = cave
def bl(at, to): return 0x94000000 | (((to - at) >> 2) & 0x3ffffff)
for site in (0x80210bb4, 0x8021142c):
    o = site - B
    assert struct.unpack_from('<I', d, o)[0] == bl(site, QOS), hex(site)
    struct.pack_into('<I', d, o, bl(site, CAVE))
open(p, 'wb').write(d)
PY

# rebuild the content certificate: swap the hash in ext 2100.603, re-sign the TBS
python3 -I - "$W/soc-fw-cert.bin" "$W/soc-fw.bin" "$W" <<'PY'
import hashlib, sys
cert, fw, w = sys.argv[1], sys.argv[2], sys.argv[3]
c = bytearray(open(cert, 'rb').read())
new = hashlib.sha256(open(fw, 'rb').read()).digest()
pre = bytes.fromhex('3031300d060960864801650304020105000420')
i = c.find(pre); assert i > 0
old = c[i + len(pre):i + len(pre) + 32]
assert hashlib.sha256(b'').digest() != old
c[i + len(pre):i + len(pre) + 32] = new
# DER: SEQ(cert) { SEQ(tbs) SEQ(alg) BITSTRING(sig) }
def hdr(b, o):
    l = b[o + 1]
    if l < 0x80: return o + 2, l
    n = l & 0x7f; return o + 2 + n, int.from_bytes(b[o + 2:o + 2 + n], 'big')
body, _ = hdr(c, 0)
tbs_s = body; tbs_b, tbs_l = hdr(c, tbs_s); tbs_e = tbs_b + tbs_l
alg_b, alg_l = hdr(c, tbs_e); bit_s = alg_b + alg_l
bit_b, bit_l = hdr(c, bit_s); assert c[bit_b] == 0 and bit_l == 385
open(w + '/tbs.der', 'wb').write(c[tbs_s:tbs_e])
open(w + '/cert.tmpl', 'wb').write(c)
open(w + '/sigoff', 'w').write(str(bit_b + 1))
PY
openssl dgst -sha256 -sigopt rsa_padding_mode:pss -sigopt rsa_pss_saltlen:32 -sigopt rsa_mgf1_md:sha256 \
  -sign "$KEY" -out "$W/sig.bin" "$W/tbs.der"
python3 -I - "$W" <<'PY'
import sys
w = sys.argv[1]
c = bytearray(open(w + '/cert.tmpl', 'rb').read()); s = open(w + '/sig.bin', 'rb').read(); o = int(open(w + '/sigoff').read())
assert len(s) == 384
c[o:o + 384] = s
open(w + '/soc-fw-cert.new', 'wb').write(c)
PY
openssl dgst -sha256 -sigopt rsa_padding_mode:pss -sigopt rsa_pss_saltlen:32 -sigopt rsa_mgf1_md:sha256 \
  -verify "$W/pub.pem" -signature "$W/sig.bin" "$W/tbs.der"
openssl x509 -inform DER -in "$W/soc-fw-cert.new" -noout >/dev/null

cp "$IN" "$OUT"
"$FIPTOOL" update --soc-fw "$W/soc-fw.bin" --soc-fw-cert "$W/soc-fw-cert.new" "$OUT" >/dev/null
"$FIPTOOL" info "$OUT"
echo "bl31 sha256 $(sha256sum < "$W/soc-fw.bin" | cut -d' ' -f1)"
echo "wrote $OUT"
