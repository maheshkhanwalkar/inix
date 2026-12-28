/*
 * The file systems to check and mount (/etc/fstab, fstab(5)), read as
 * BSD's getfsent(3) reads them.
 */
#ifndef _FSTAB_H
#define _FSTAB_H

#ifdef __cplusplus
extern "C" {
#endif

#define _PATH_FSTAB     "/etc/fstab"

#define FSTAB_RW        "rw"    /* fs_type: read-write */
#define FSTAB_RO        "ro"    /* read-only */
#define FSTAB_XX        "xx"    /* not mounted by mount -a (noauto) */

struct fstab {
	char *fs_spec;          /* what: blk/sd0p1, LABEL=name, UUID=id, or a directory */
	char *fs_file;          /* where: the mount point */
	char *fs_vfstype;       /* ext2fs, msdosfs, bind or union */
	char *fs_mntops;        /* the options, by commas */
	char *fs_type;          /* FSTAB_RW, FSTAB_RO or FSTAB_XX, from the options */
	int fs_freq;            /* (dump's; kept) */
	int fs_passno;          /* fsck's pass: 0 is none */
};

struct fstab *getfsent(void);
struct fstab *getfsspec(const char *spec);
struct fstab *getfsfile(const char *file);
int setfsent(void);
void endfsent(void);

#ifdef __cplusplus
}
#endif

#endif
