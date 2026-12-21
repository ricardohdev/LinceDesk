import hashlib
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms

print('pbkdf2_64', hashlib.pbkdf2_hmac('sha256', b'password', b'salt', 4096, 64).hex())
key = bytes(range(32))
nonce = bytearray(12)
nonce[7] = 0x4A
pt = b"Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it."
c = Cipher(algorithms.ChaCha20(key, bytes([1, 0, 0, 0]) + bytes(nonce)), mode=None).encryptor()
ct = c.update(pt) + c.finalize()
print('chacha64', ct[:64].hex())
