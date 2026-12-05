"""Builds tools/test_crypto.cpp with zig's clang and checks its output against
python-aidot's own aes_utils and the `cryptography` package.
Usage: python tools/test_crypto.py   (needs: pip install ziglang cryptography)"""
import base64, os, subprocess, sys, tempfile, importlib.util
from cryptography.hazmat.primitives.asymmetric import rsa, padding
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

here = os.path.dirname(os.path.abspath(__file__))
exe = os.path.join(tempfile.mkdtemp(), "test_crypto.exe")
subprocess.check_call([sys.executable, "-m", "ziglang", "c++", "-std=c++17", "-O2",
                       os.path.join(here, "test_crypto.cpp"), "-o", exe])

aes_utils = None
lib = os.environ.get("PYTHON_AIDOT_AES_UTILS")
if lib:
    spec = importlib.util.spec_from_file_location("aes_utils", lib)
    aes_utils = importlib.util.module_from_spec(spec); spec.loader.exec_module(aes_utils)

key = rsa.generate_private_key(public_exponent=65537, key_size=1024)
n_hex = format(key.public_key().public_numbers().n, "0256x")
out = subprocess.check_output([exe, n_hex], text=True).splitlines()

def ecb_decrypt(k, c):
    d = Cipher(algorithms.AES(k), modes.ECB()).decryptor()
    p = d.update(c) + d.finalize()
    return p[: -p[-1]]

fails = 0; counts = {}
for line in out:
    kind, *f = line.split(" ")
    counts[kind] = counts.get(kind, 0) + 1
    if kind == "AES":
        k, m, c = (bytes.fromhex(x) if x else b"" for x in f[1:4]) if len(f) == 4 else (bytes.fromhex(f[1]), b"", bytes.fromhex(f[2]))
        ok = ecb_decrypt(k, c) == m
    elif kind == "DISC":
        c = bytes.fromhex(f[0]); k = b"T54uednca587".ljust(32, b"\x00")
        txt = aes_utils.aes_decrypt(c, bytearray(k)) if aes_utils else ecb_decrypt(k, c).decode()
        ok = txt.startswith('{"protocolVer"')
    elif kind == "RSA":
        pt = key.decrypt(base64.b64decode(f[0]), padding.PKCS1v15())
        ok = pt == "hunter2-Passw0rd!é".encode()
    elif kind == "B64":
        ok = (f[1] if len(f) > 1 else "") == base64.b64encode(b"abcd"[: int(f[0])]).decode()
    else:
        ok = False
    if not ok:
        fails += 1; print("FAIL:", line[:120])
print("checked", counts, "python-aidot aes_utils used" if aes_utils else "")
print("ALL PASS" if fails == 0 else f"{fails} FAILURES"); sys.exit(1 if fails else 0)
