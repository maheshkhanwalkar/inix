/* Process credentials on top of SYS_getcred and SYS_setcred. */
#include <errno.h>
#include <unistd.h>
#include <inix/sys.h>
#include "../gen/fd.h"

static struct ucred get(void)
{
	struct ucred cr;
	sys_getcred(&cr);
	return cr;
}

uid_t getuid(void)  { return get().uid; }
uid_t geteuid(void) { return get().uid; }
gid_t getgid(void)  { return get().gid; }
gid_t getegid(void) { return get().gid; }

int getgroups(int size, gid_t list[])
{
	struct ucred cr = get();
	if (size == 0)
		return cr.ngroups;
	if (size < (int)cr.ngroups)
		return __seterr(-EINVAL);
	for (uint32_t i = 0; i < cr.ngroups; i++)
		list[i] = cr.groups[i];
	return cr.ngroups;
}

int setuid(uid_t uid)
{
	struct ucred cr = get();
	cr.uid = uid;
	return __seterr(sys_setcred(&cr));
}

int setgid(gid_t gid)
{
	struct ucred cr = get();
	cr.gid = gid;
	return __seterr(sys_setcred(&cr));
}

int setgroups(size_t size, const gid_t *list)
{
	struct ucred cr = get();
	if (size > NGROUPS_MAX)
		return __seterr(-EINVAL);
	cr.ngroups = size;
	for (size_t i = 0; i < size; i++)
		cr.groups[i] = list[i];
	return __seterr(sys_setcred(&cr));
}
