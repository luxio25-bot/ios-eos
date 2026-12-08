#!/usr/bin/env python3
"""
Append an Android Verified Boot 2.0 (libavb 1.2.0) SHA256_RSA2048 AVB0 hash
descriptor and 64-byte AVBf footer to a boot.img (default 64 MiB partition).

Why this is required on Redmi 10 / 2022 (eos, MT6768, V14.0.8.0.TKUEUXM):
  1. `fastboot boot` (`cmd_boot` @ 0x4c429408 in lk.img) calls
     `load_bootinfo_bootimg_hdr(void)` (@ 0x4c44ce14), which ignores `r0`
     (0x4e000000) and reads `mboot_buf_tbl["boot"]` (@ 0x4c55f9a4+0xc), which is
     only populated by `avb_slot_verify` during storage slot boot (`boot_a`/`boot_b`).
  2. During unlocked slot boot (`lock_state == unlocked`, `ALLOW_VERIFICATION_ERROR`),
     `lk.img` helper `0x4c45cde4` accepts AvbSlotVerifyResult `{0, 3, 4, 5}`
     (OK / VERIFICATION / ROLLBACK / PUBLIC_KEY_REJECTED), but REJECTS `6`
     (`ERROR_INVALID_METADATA`, returned when `AVBf` is missing and `vbmeta` is
     untouched stock). Signing with an ephemeral/deterministic RSA-2048 key
     produces valid AVB0 metadata + `PUBLIC_KEY_REJECTED` (5), booting cleanly
     on an unlocked bootloader with untouched stock `vbmeta_a`/`vbmeta_b`.
"""
import hashlib
import os
import struct
import sys
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding, rsa

BOOT_PARTITION_SIZE = 64 * 1024 * 1024  # 67,108,864 bytes (stock eos boot_a/boot_b)
PAGE_ALIGN = 4096


def align_up(val: int, align: int) -> int:
    return (val + align - 1) & ~(align - 1)


def get_or_create_key(key_path: str) -> rsa.RSAPrivateKey:
    if os.path.exists(key_path):
        with open(key_path, "rb") as f:
            return serialization.load_pem_private_key(f.read(), password=None)
    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    os.makedirs(os.path.dirname(key_path), exist_ok=True)
    with open(key_path, "wb") as f:
        f.write(
            key.private_bytes(
                serialization.Encoding.PEM,
                serialization.PrivateFormat.TraditionalOpenSSL,
                serialization.NoEncryption(),
            )
        )
    return key


def build_rsa2048_pubkey_blob(pub: rsa.RSAPublicKey) -> bytes:
    n = pub.public_numbers().n
    key_num_bits = 2048
    n0inv = (2**32 - pow(n, -1, 2**32)) % (2**32)
    rr = pow(2, 4096, n)
    return (
        struct.pack(">II", key_num_bits, n0inv)
        + n.to_bytes(256, "big")
        + rr.to_bytes(256, "big")
    )


def add_hash_footer(img_path: str, part_size: int = BOOT_PARTITION_SIZE, part_name: bytes = b"boot") -> None:
    with open(img_path, "rb") as f:
        # Strip any pre-existing AVBf footer if rebuilding in place
        f.seek(0, os.SEEK_END)
        cur_len = f.tell()
        if cur_len >= 64:
            f.seek(cur_len - 64)
            ftr = f.read(64)
            if ftr[:4] == b"AVBf":
                _, _, _, orig_sz, _, _ = struct.unpack(">4sIIQQQ", ftr[:36])
                if 0 < orig_sz < cur_len:
                    cur_len = orig_sz
        f.seek(0)
        payload = f.read(cur_len)

    orig_img_sz = len(payload)
    salt = hashlib.sha256(b"ios-eos-avb-salt:" + part_name).digest()  # 32 bytes
    digest = hashlib.sha256(salt + payload).digest()  # 32 bytes

    # AvbHashDescriptor (tag = 2 = AVB_DESCRIPTOR_TAG_HASH)
    plen = len(part_name)
    slen = len(salt)
    dlen = len(digest)
    body_len = 116 + plen + slen + dlen
    nbf = align_up(body_len, 8)
    pad_desc = b"\x00" * (nbf - body_len)
    hash_alg = b"sha256" + b"\x00" * 26
    hash_desc = (
        struct.pack(
            ">QQQ32sIIII60s",
            2,            # AVB_DESCRIPTOR_TAG_HASH
            nbf,          # num_bytes_following (8-byte aligned)
            orig_img_sz,  # image_size
            hash_alg,
            plen,
            slen,
            dlen,
            0,            # flags
            b"\x00" * 60,
        )
        + part_name
        + salt
        + digest
        + pad_desc
    )
    assert len(hash_desc) == 16 + nbf

    key_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), ".avb_testkey_rsa2048.pem")
    priv = get_or_create_key(key_path)
    pub_blob = build_rsa2048_pubkey_blob(priv.public_key())
    assert len(pub_blob) == 520

    desc_off = 0
    desc_sz = len(hash_desc)
    pubk_off = desc_sz
    pubk_sz = len(pub_blob)
    pubkm_off = pubk_off + pubk_sz
    pubkm_sz = 0
    aux_raw = hash_desc + pub_blob
    aux_sz = align_up(len(aux_raw), 64)
    aux_block = aux_raw + b"\x00" * (aux_sz - len(aux_raw))

    # Auth block for SHA256_RSA2048 (alg = 1): 32B hash + 256B signature = 288 -> 64B-aligned = 320
    auth_sz = 320
    alg = 1  # AVB_ALGORITHM_TYPE_SHA256_RSA2048
    hash_off, hash_sz = 0, 32
    sig_off, sig_sz = 32, 256
    rel_str = b"avbtool 1.2.0" + b"\x00" * (48 - 13)

    hdr_fmt = ">4sIIQQI11QII48s80s"
    header = struct.pack(
        hdr_fmt,
        b"AVB0",
        1, 0,              # required_libavb_version 1.0
        auth_sz,
        aux_sz,
        alg,
        hash_off, hash_sz,
        sig_off, sig_sz,
        pubk_off, pubk_sz,
        pubkm_off, pubkm_sz,
        desc_off, desc_sz,
        0,                 # rollback_index
        0,                 # flags
        0,                 # rollback_index_location
        rel_str,
        b"\x00" * 80,
    )
    assert len(header) == 256

    to_sign = header + aux_block
    hdr_aux_hash = hashlib.sha256(to_sign).digest()
    signature = priv.sign(to_sign, padding.PKCS1v15(), hashes.SHA256())
    assert len(signature) == 256
    auth_block = hdr_aux_hash + signature + b"\x00" * (auth_sz - 32 - 256)

    vbmeta_blob = header + auth_block + aux_block
    vbmeta_off = align_up(orig_img_sz, PAGE_ALIGN)
    if vbmeta_off + len(vbmeta_blob) + 64 > part_size:
        raise ValueError(f"Image too large ({orig_img_sz}) for partition size {part_size}")

    footer = struct.pack(
        ">4sIIQQQ28s",
        b"AVBf",
        1, 0,              # AvbFooter version 1.0
        orig_img_sz,
        vbmeta_off,
        len(vbmeta_blob),
        b"\x00" * 28,
    )
    assert len(footer) == 64

    # Write sparsely so 64 MiB logical file only uses actual payload disk blocks on ext4
    with open(img_path, "r+b") as f:
        f.truncate(orig_img_sz)
        f.seek(vbmeta_off)
        f.write(vbmeta_blob)
        f.seek(part_size - 64)
        f.write(footer)


if __name__ == "__main__":
    if len(sys.argv) < 2 or len(sys.argv) > 3:
        print(f"Usage: {sys.argv[0]} <boot.img> [partition_size_bytes]", file=sys.stderr)
        sys.exit(1)
    psize = int(sys.argv[2], 0) if len(sys.argv) == 3 else BOOT_PARTITION_SIZE
    add_hash_footer(sys.argv[1], psize)
