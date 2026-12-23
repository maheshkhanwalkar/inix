/* What SYS_reboot does. */
#ifndef _SYS_REBOOT_H_
#define _SYS_REBOOT_H_

#define RB_AUTOBOOT  0          /* restart the machine */
#define RB_HALT      1          /* stop the processors, leave the power on */
#define RB_POWEROFF  2          /* turn the power off (halt if we cannot) */

#ifndef _KERNEL
/* Ask init to unmount everything and then do 'how' (root only; see INIT_REBOOT). */
int reboot(int how);
#endif

#endif
