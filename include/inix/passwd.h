/*
 * Password hashing (Inix specific).
 *
 * Hashes look like "$pbkdf2-sha256$20000$<salt>$<hash>": PBKDF2 with
 * HMAC-SHA256 (RFC 8018), the iteration count, a random salt (hex,
 * used as text) and the 32-byte result in hex.  tools/mkpasswd.py
 * makes the same hashes on the build host.
 */
#ifndef _INIX_PASSWD_H_
#define _INIX_PASSWD_H_

#include <stdbool.h>
#include <stddef.h>

#define PW_HASH_MAX 128

/* Hash a password with a new salt into out (PW_HASH_MAX bytes); 0 or -errno. */
int pw_hash(const char *password, char *out, size_t outlen);

/* Does the password match the hash?  Locked hashes ("*", "!...") never do. */
bool pw_check(const char *password, const char *hash);

#endif
