#!/usr/bin/env python3
"""Print an Inix password hash (see include/inix/passwd.h).

    mkpasswd.py PASSWORD

An empty password gives "*", which locks the account.
"""
import hashlib
import os
import sys

ITERATIONS = 20000

def pw_hash(password):
    if not password:
        return "*"
    salt = os.urandom(8).hex()
    dk = hashlib.pbkdf2_hmac("sha256", password.encode(), salt.encode(), ITERATIONS)
    return "$pbkdf2-sha256$%d$%s$%s" % (ITERATIONS, salt, dk.hex())

if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: mkpasswd.py PASSWORD")
    print(pw_hash(sys.argv[1]))
