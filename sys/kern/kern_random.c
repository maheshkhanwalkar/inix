/*
 * Random numbers for user space (SYS_getrandom).
 *
 * They come from the CPU's generator when it has one.  Otherwise they
 * come from a state stirred with the cycle counter and the clock at
 * every call and scrambled with splitmix64: unpredictable enough for
 * hash table seeds, but NOT fit for cryptography.  The kernel says so
 * once at the first such call.
 */
#include <sys/errno.h>
#include <sys/machdep.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <vm/vm_map.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>

static uint64_t state;

static uint64_t splitmix64(uint64_t *s)
{
	uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

static uint64_t random64(void)
{
	static bool warned;
	uint64_t v;

	if (cpu_random(&v))
		return v;
	if (!warned) {
		log(LOG_WARNING, "random: no hardware generator; randomness is weak\n");
		warned = true;
	}
	state ^= cpu_counter() ^ (nanouptime() << 17);
	return splitmix64(&state);
}

#define GETRANDOM_MAX 256

/* getrandom(buf, len): fill a user buffer of at most GETRANDOM_MAX bytes. */
long sys_getrandom(struct trap_frame *f)
{
	void *ubuf = (void *)frame_arg(f, 0);
	size_t len = frame_arg(f, 1);
	uint8_t buf[GETRANDOM_MAX];

	if (len > GETRANDOM_MAX)
		return -EINVAL;
	for (size_t i = 0; i < len; i += 8) {
		uint64_t v = random64();
		memcpy(buf + i, &v, len - i < 8 ? len - i : 8);
	}
	return copyout(buf, ubuf, len) ? -EFAULT : (long)len;
}
