/*
 * <linux/input-event-codes.h>: the types and codes of Linux's input
 * events (evdev), with Linux's numbers: what /dev/input/eventN gives
 * (servers/evdev).  The keys are those a PC or USB keyboard has, and
 * the buttons and axes are those of mice, touchpads and tablets; the
 * programs that need every code Linux names (libevdev, libinput) bring
 * their own copy of this header.
 */
#ifndef _LINUX_INPUT_EVENT_CODES_H
#define _LINUX_INPUT_EVENT_CODES_H

/* Properties of a device (EVIOCGPROP). */
#define INPUT_PROP_POINTER              0x00    /* needs a pointer on the screen */
#define INPUT_PROP_DIRECT               0x01    /* on the screen (a touchscreen) */
#define INPUT_PROP_BUTTONPAD            0x02    /* a touchpad that is its button */
#define INPUT_PROP_SEMI_MT              0x03
#define INPUT_PROP_TOPBUTTONPAD         0x04
#define INPUT_PROP_POINTING_STICK       0x05
#define INPUT_PROP_ACCELEROMETER        0x06
#define INPUT_PROP_MAX                  0x1f
#define INPUT_PROP_CNT                  (INPUT_PROP_MAX + 1)

/* Event types. */
#define EV_SYN                  0x00    /* the events before it are complete */
#define EV_KEY                  0x01    /* keys and buttons */
#define EV_REL                  0x02    /* relative motion */
#define EV_ABS                  0x03    /* absolute positions */
#define EV_MSC                  0x04
#define EV_SW                   0x05    /* switches (a lid) */
#define EV_LED                  0x11
#define EV_SND                  0x12
#define EV_REP                  0x14    /* the device's key repeat */
#define EV_FF                   0x15    /* force feedback */
#define EV_PWR                  0x16
#define EV_FF_STATUS            0x17
#define EV_MAX                  0x1f
#define EV_CNT                  (EV_MAX + 1)

/* EV_SYN. */
#define SYN_REPORT              0
#define SYN_CONFIG              1
#define SYN_MT_REPORT           2
#define SYN_DROPPED             3       /* events were lost: ask for the state again */
#define SYN_MAX                 0xf
#define SYN_CNT                 (SYN_MAX + 1)

/* Keys, by where they are on a US keyboard. */
#define KEY_RESERVED            0
#define KEY_ESC                 1
#define KEY_1                   2
#define KEY_2                   3
#define KEY_3                   4
#define KEY_4                   5
#define KEY_5                   6
#define KEY_6                   7
#define KEY_7                   8
#define KEY_8                   9
#define KEY_9                   10
#define KEY_0                   11
#define KEY_MINUS               12
#define KEY_EQUAL               13
#define KEY_BACKSPACE           14
#define KEY_TAB                 15
#define KEY_Q                   16
#define KEY_W                   17
#define KEY_E                   18
#define KEY_R                   19
#define KEY_T                   20
#define KEY_Y                   21
#define KEY_U                   22
#define KEY_I                   23
#define KEY_O                   24
#define KEY_P                   25
#define KEY_LEFTBRACE           26
#define KEY_RIGHTBRACE          27
#define KEY_ENTER               28
#define KEY_LEFTCTRL            29
#define KEY_A                   30
#define KEY_S                   31
#define KEY_D                   32
#define KEY_F                   33
#define KEY_G                   34
#define KEY_H                   35
#define KEY_J                   36
#define KEY_K                   37
#define KEY_L                   38
#define KEY_SEMICOLON           39
#define KEY_APOSTROPHE          40
#define KEY_GRAVE               41
#define KEY_LEFTSHIFT           42
#define KEY_BACKSLASH           43
#define KEY_Z                   44
#define KEY_X                   45
#define KEY_C                   46
#define KEY_V                   47
#define KEY_B                   48
#define KEY_N                   49
#define KEY_M                   50
#define KEY_COMMA               51
#define KEY_DOT                 52
#define KEY_SLASH               53
#define KEY_RIGHTSHIFT          54
#define KEY_KPASTERISK          55
#define KEY_LEFTALT             56
#define KEY_SPACE               57
#define KEY_CAPSLOCK            58
#define KEY_F1                  59
#define KEY_F2                  60
#define KEY_F3                  61
#define KEY_F4                  62
#define KEY_F5                  63
#define KEY_F6                  64
#define KEY_F7                  65
#define KEY_F8                  66
#define KEY_F9                  67
#define KEY_F10                 68
#define KEY_NUMLOCK             69
#define KEY_SCROLLLOCK          70
#define KEY_KP7                 71
#define KEY_KP8                 72
#define KEY_KP9                 73
#define KEY_KPMINUS             74
#define KEY_KP4                 75
#define KEY_KP5                 76
#define KEY_KP6                 77
#define KEY_KPPLUS              78
#define KEY_KP1                 79
#define KEY_KP2                 80
#define KEY_KP3                 81
#define KEY_KP0                 82
#define KEY_KPDOT               83
#define KEY_ZENKAKUHANKAKU      85
#define KEY_102ND               86      /* left of Z on ISO keyboards */
#define KEY_F11                 87
#define KEY_F12                 88
#define KEY_RO                  89
#define KEY_KATAKANA            90
#define KEY_HIRAGANA            91
#define KEY_HENKAN              92
#define KEY_KATAKANAHIRAGANA    93
#define KEY_MUHENKAN            94
#define KEY_KPJPCOMMA           95
#define KEY_KPENTER             96
#define KEY_RIGHTCTRL           97
#define KEY_KPSLASH             98
#define KEY_SYSRQ               99
#define KEY_RIGHTALT            100
#define KEY_LINEFEED            101
#define KEY_HOME                102
#define KEY_UP                  103
#define KEY_PAGEUP              104
#define KEY_LEFT                105
#define KEY_RIGHT               106
#define KEY_END                 107
#define KEY_DOWN                108
#define KEY_PAGEDOWN            109
#define KEY_INSERT              110
#define KEY_DELETE              111
#define KEY_MACRO               112
#define KEY_MUTE                113
#define KEY_VOLUMEDOWN          114
#define KEY_VOLUMEUP            115
#define KEY_POWER               116
#define KEY_KPEQUAL             117
#define KEY_KPPLUSMINUS         118
#define KEY_PAUSE               119
#define KEY_SCALE               120
#define KEY_KPCOMMA             121
#define KEY_HANGEUL             122
#define KEY_HANJA               123
#define KEY_YEN                 124
#define KEY_LEFTMETA            125
#define KEY_RIGHTMETA           126
#define KEY_COMPOSE             127     /* the menu key */
#define KEY_F13                 183
#define KEY_F14                 184
#define KEY_F15                 185
#define KEY_F16                 186
#define KEY_F17                 187
#define KEY_F18                 188
#define KEY_F19                 189
#define KEY_F20                 190
#define KEY_F21                 191
#define KEY_F22                 192
#define KEY_F23                 193
#define KEY_F24                 194
#define KEY_UNKNOWN             240

/* Buttons. */
#define BTN_MISC                0x100
#define BTN_0                   0x100
#define BTN_MOUSE               0x110
#define BTN_LEFT                0x110
#define BTN_RIGHT               0x111
#define BTN_MIDDLE              0x112
#define BTN_SIDE                0x113
#define BTN_EXTRA               0x114
#define BTN_FORWARD             0x115
#define BTN_BACK                0x116
#define BTN_TASK                0x117
#define BTN_JOYSTICK            0x120
#define BTN_GAMEPAD             0x130
#define BTN_DIGI                0x140
#define BTN_TOOL_PEN            0x140
#define BTN_TOOL_RUBBER         0x141
#define BTN_TOOL_FINGER         0x145
#define BTN_TOOL_MOUSE          0x146
#define BTN_TOUCH               0x14a
#define BTN_STYLUS              0x14b
#define BTN_STYLUS2             0x14c
#define BTN_TOOL_DOUBLETAP      0x14d
#define BTN_TOOL_TRIPLETAP      0x14e
#define BTN_TOOL_QUADTAP        0x14f
#define BTN_WHEEL               0x150

#define KEY_MAX                 0x2ff
#define KEY_CNT                 (KEY_MAX + 1)

/* Relative axes: x right, y down, the wheel away from the user. */
#define REL_X                   0x00
#define REL_Y                   0x01
#define REL_Z                   0x02
#define REL_RX                  0x03
#define REL_RY                  0x04
#define REL_RZ                  0x05
#define REL_HWHEEL              0x06
#define REL_DIAL                0x07
#define REL_WHEEL               0x08
#define REL_MISC                0x09
#define REL_RESERVED            0x0a
#define REL_WHEEL_HI_RES        0x0b    /* 120 to a notch */
#define REL_HWHEEL_HI_RES       0x0c
#define REL_MAX                 0x0f
#define REL_CNT                 (REL_MAX + 1)

/* Absolute axes. */
#define ABS_X                   0x00
#define ABS_Y                   0x01
#define ABS_Z                   0x02
#define ABS_RX                  0x03
#define ABS_RY                  0x04
#define ABS_RZ                  0x05
#define ABS_THROTTLE            0x06
#define ABS_RUDDER              0x07
#define ABS_WHEEL               0x08
#define ABS_GAS                 0x09
#define ABS_BRAKE               0x0a
#define ABS_HAT0X               0x10
#define ABS_HAT0Y               0x11
#define ABS_PRESSURE            0x18
#define ABS_DISTANCE            0x19
#define ABS_TILT_X              0x1a
#define ABS_TILT_Y              0x1b
#define ABS_TOOL_WIDTH          0x1c
#define ABS_VOLUME              0x20
#define ABS_MISC                0x28
#define ABS_RESERVED            0x2e
#define ABS_MT_SLOT             0x2f    /* the touch the next events are of */
#define ABS_MT_TOUCH_MAJOR      0x30
#define ABS_MT_TOUCH_MINOR      0x31
#define ABS_MT_WIDTH_MAJOR      0x32
#define ABS_MT_WIDTH_MINOR      0x33
#define ABS_MT_ORIENTATION      0x34
#define ABS_MT_POSITION_X       0x35
#define ABS_MT_POSITION_Y       0x36
#define ABS_MT_TOOL_TYPE        0x37
#define ABS_MT_BLOB_ID          0x38
#define ABS_MT_TRACKING_ID      0x39
#define ABS_MT_PRESSURE         0x3a
#define ABS_MT_DISTANCE         0x3b
#define ABS_MT_TOOL_X           0x3c
#define ABS_MT_TOOL_Y           0x3d
#define ABS_MAX                 0x3f
#define ABS_CNT                 (ABS_MAX + 1)

/* Switches. */
#define SW_LID                  0x00
#define SW_TABLET_MODE          0x01
#define SW_HEADPHONE_INSERT     0x02
#define SW_MAX                  0x10
#define SW_CNT                  (SW_MAX + 1)

/* Miscellaneous. */
#define MSC_SERIAL              0x00
#define MSC_PULSELED            0x01
#define MSC_GESTURE             0x02
#define MSC_RAW                 0x03
#define MSC_SCAN                0x04    /* the key's own code, before it was made a KEY_ */
#define MSC_TIMESTAMP           0x05
#define MSC_MAX                 0x07
#define MSC_CNT                 (MSC_MAX + 1)

/* LEDs. */
#define LED_NUML                0x00
#define LED_CAPSL               0x01
#define LED_SCROLLL             0x02
#define LED_COMPOSE             0x03
#define LED_KANA                0x04
#define LED_MAX                 0x0f
#define LED_CNT                 (LED_MAX + 1)

/* Key repeat (EVIOCGREP): the delay and the period, in milliseconds. */
#define REP_DELAY               0x00
#define REP_PERIOD              0x01
#define REP_MAX                 0x01
#define REP_CNT                 (REP_MAX + 1)

/* Sounds. */
#define SND_CLICK               0x00
#define SND_BELL                0x01
#define SND_TONE                0x02
#define SND_MAX                 0x07
#define SND_CNT                 (SND_MAX + 1)

#endif
