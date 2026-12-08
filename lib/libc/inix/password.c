/* Password hashing: PBKDF2-HMAC-SHA256 (see <inix/passwd.h>). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/passwd.h>
#include <inix/sha256.h>

#define ITERATIONS 20000
#define PREFIX     "$pbkdf2-sha256$"

/*
 * PBKDF2 for one 32-byte block.  The HMAC key is the password every
 * time, so its inner and outer hash states are computed once and copied:
 * two compressions per iteration instead of four.
 */
static void pbkdf2(const char *password, const char *salt, unsigned iterations,
		   uint8_t out[SHA256_LEN])
{
	uint8_t k[SHA256_BLOCK] = { 0 }, pad[SHA256_BLOCK], u[SHA256_LEN];
	struct sha256 inner, outer, c;
	size_t plen = strlen(password);

	if (plen > SHA256_BLOCK) {
		sha256_init(&c);
		sha256_update(&c, password, plen);
		sha256_final(&c, k);
	} else {
		memcpy(k, password, plen);
	}
	for (int i = 0; i < SHA256_BLOCK; i++)
		pad[i] = k[i] ^ 0x36;
	sha256_init(&inner);
	sha256_update(&inner, pad, SHA256_BLOCK);
	for (int i = 0; i < SHA256_BLOCK; i++)
		pad[i] = k[i] ^ 0x5c;
	sha256_init(&outer);
	sha256_update(&outer, pad, SHA256_BLOCK);

	/* U1 = HMAC(password, salt || 00000001) */
	static const uint8_t one[4] = { 0, 0, 0, 1 };
	c = inner;
	sha256_update(&c, salt, strlen(salt));
	sha256_update(&c, one, 4);
	sha256_final(&c, u);
	c = outer;
	sha256_update(&c, u, SHA256_LEN);
	sha256_final(&c, u);
	memcpy(out, u, SHA256_LEN);

	/* U(i) = HMAC(password, U(i-1)); the result is U1 ^ U2 ^ ... */
	for (unsigned i = 1; i < iterations; i++) {
		c = inner;
		sha256_update(&c, u, SHA256_LEN);
		sha256_final(&c, u);
		c = outer;
		sha256_update(&c, u, SHA256_LEN);
		sha256_final(&c, u);
		for (int j = 0; j < SHA256_LEN; j++)
			out[j] ^= u[j];
	}
}

static void hex(const uint8_t *p, size_t n, char *out)
{
	for (size_t i = 0; i < n; i++)
		sprintf(out + 2 * i, "%02x", p[i]);
}

int pw_hash(const char *password, char *out, size_t outlen)
{
	uint8_t raw[8], dk[SHA256_LEN];
	char salt[2 * sizeof(raw) + 1], dkhex[2 * SHA256_LEN + 1];

	if (getentropy(raw, sizeof(raw)) < 0)
		return -errno;
	hex(raw, sizeof(raw), salt);
	pbkdf2(password, salt, ITERATIONS, dk);
	hex(dk, sizeof(dk), dkhex);
	int n = snprintf(out, outlen, PREFIX "%u$%s$%s", ITERATIONS, salt, dkhex);
	return n < (int)outlen ? 0 : -ERANGE;
}

bool pw_check(const char *password, const char *hash)
{
	char salt[64], want[2 * SHA256_LEN + 1], got[2 * SHA256_LEN + 1];
	uint8_t dk[SHA256_LEN];
	unsigned long iterations;

	if (strncmp(hash, PREFIX, strlen(PREFIX)) != 0)
		return false;                   /* locked, or a format we do not know */
	const char *p = hash + strlen(PREFIX);
	char *end;
	iterations = strtoul(p, &end, 10);
	if (*end != '$' || iterations == 0 || iterations > 10000000)
		return false;
	p = end + 1;
	size_t slen = strcspn(p, "$");
	if (slen == 0 || slen >= sizeof(salt) || p[slen] != '$' || strlen(p + slen + 1) != 2 * SHA256_LEN)
		return false;
	memcpy(salt, p, slen);
	salt[slen] = '\0';
	strcpy(want, p + slen + 1);

	pbkdf2(password, salt, iterations, dk);
	hex(dk, sizeof(dk), got);
	/* Compare in constant time. */
	unsigned diff = 0;
	for (int i = 0; i < 2 * SHA256_LEN; i++)
		diff |= (unsigned)(got[i] ^ want[i]);
	return diff == 0;
}
