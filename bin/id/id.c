/* id: print the user and group ids of this process, with their names. */
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <unistd.h>
#include <inix/sys/ucred.h>

static void group(gid_t gid)
{
	struct group *gr = getgrgid(gid);
	printf(gr ? "%u(%s)" : "%u", gid, gr ? gr->gr_name : "");
}

int main(void)
{
	gid_t groups[NGROUPS_MAX];
	int n = getgroups(NGROUPS_MAX, groups);
	struct passwd *pw = getpwuid(getuid());

	printf(pw ? "uid=%u(%s) gid=" : "uid=%u gid=", getuid(), pw ? pw->pw_name : "");
	group(getgid());
	printf(" groups=");
	group(getgid());
	for (int i = 0; i < n; i++) {
		putchar(',');
		group(groups[i]);
	}
	putchar('\n');
	return 0;
}
