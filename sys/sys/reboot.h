/* What SYS_reboot does (Linux's values, as in its <sys/reboot.h>). */
#ifndef _SYS_REBOOT_H_
#define _SYS_REBOOT_H_

#define RB_AUTOBOOT     0x01234567      /* restart the machine */
#define RB_HALT_SYSTEM  0xcdef0123      /* stop the processors, leave the power on */
#define RB_POWER_OFF    0x4321fedc      /* turn the power off (halt if we cannot) */

#endif
