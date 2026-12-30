/*
 * <linux/input-event-codes.h>: the types and codes of Linux's input
 * events (evdev), with Linux's numbers: what /dev/input/eventN gives
 * (servers/evdev).  The keys are those a PC or USB keyboard has, with
 * the media and desktop keys of more, and laptops' (brightness, Wi-Fi);
 * the buttons and axes are those of mice, touchpads and tablets, with
 * the ends of the other ranges of buttons and keys.  The programs that
 * need every code Linux names (libevdev, libinput) bring their own copy
 * of this header.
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
#define KEY_MIN_INTERESTING     KEY_MUTE        /* (the first a program may want to watch) */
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

/* Keys of more than a PC's 104: media, the desktop's, laptops' Fn keys. */
#define KEY_STOP                128
#define KEY_AGAIN               129
#define KEY_PROPS               130
#define KEY_UNDO                131
#define KEY_FRONT               132
#define KEY_COPY                133
#define KEY_OPEN                134
#define KEY_PASTE               135
#define KEY_FIND                136
#define KEY_CUT                 137
#define KEY_HELP                138
#define KEY_MENU                139
#define KEY_CALC                140
#define KEY_SETUP               141
#define KEY_SLEEP               142
#define KEY_WAKEUP              143
#define KEY_FILE                144
#define KEY_WWW                 150
#define KEY_SCREENLOCK          152
#define KEY_CYCLEWINDOWS        154
#define KEY_MAIL                155
#define KEY_BOOKMARKS           156
#define KEY_COMPUTER            157
#define KEY_BACK                158
#define KEY_FORWARD             159
#define KEY_EJECTCD             161
#define KEY_NEXTSONG            163
#define KEY_PLAYPAUSE           164
#define KEY_PREVIOUSSONG        165
#define KEY_STOPCD              166
#define KEY_RECORD              167
#define KEY_REWIND              168
#define KEY_PHONE               169
#define KEY_CONFIG              171
#define KEY_HOMEPAGE            172
#define KEY_REFRESH             173
#define KEY_EXIT                174
#define KEY_SCROLLUP            177
#define KEY_SCROLLDOWN          178
#define KEY_KPLEFTPAREN         179
#define KEY_KPRIGHTPAREN        180
#define KEY_NEW                 181
#define KEY_REDO                182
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
#define KEY_PLAYCD              200
#define KEY_PAUSECD             201
#define KEY_SUSPEND             205
#define KEY_CLOSE               206
#define KEY_PLAY                207
#define KEY_FASTFORWARD         208
#define KEY_PRINT               210
#define KEY_CAMERA              212
#define KEY_SOUND               213
#define KEY_EMAIL               215
#define KEY_SEARCH              217
#define KEY_CANCEL              223
#define KEY_BRIGHTNESSDOWN      224
#define KEY_BRIGHTNESSUP        225
#define KEY_MEDIA               226
#define KEY_SWITCHVIDEOMODE     227     /* the display (Fn-F8 and the like) */
#define KEY_KBDILLUMTOGGLE      228
#define KEY_KBDILLUMDOWN        229
#define KEY_KBDILLUMUP          230
#define KEY_SAVE                234
#define KEY_DOCUMENTS           235
#define KEY_BATTERY             236
#define KEY_BLUETOOTH           237
#define KEY_WLAN                238
#define KEY_UNKNOWN             240
#define KEY_BRIGHTNESS_CYCLE    243
#define KEY_DISPLAY_OFF         245
#define KEY_RFKILL              247
#define KEY_MICMUTE             248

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
#define BTN_DEAD                0x12f   /* (the last of a joystick's) */
#define BTN_GAMEPAD             0x130
#define BTN_DIGI                0x140
#define BTN_TOOL_PEN            0x140
#define BTN_TOOL_RUBBER         0x141
#define BTN_TOOL_BRUSH          0x142
#define BTN_TOOL_PENCIL         0x143
#define BTN_TOOL_AIRBRUSH       0x144
#define BTN_TOOL_FINGER         0x145
#define BTN_TOOL_MOUSE          0x146
#define BTN_TOOL_LENS           0x147
#define BTN_TOOL_QUINTTAP       0x148   /* five fingers on a touchpad */
#define BTN_STYLUS3             0x149
#define BTN_TOUCH               0x14a
#define BTN_STYLUS              0x14b
#define BTN_STYLUS2             0x14c
#define BTN_TOOL_DOUBLETAP      0x14d
#define BTN_TOOL_TRIPLETAP      0x14e
#define BTN_TOOL_QUADTAP        0x14f
#define BTN_WHEEL               0x150
#define BTN_GEAR_DOWN           0x150
#define BTN_GEAR_UP             0x151   /* (the last of the first buttons) */

/*
 * The ends of the ranges of keys and buttons after those: remote
 * controls' keys, a gamepad's D-pad, more keys, and the buttons of
 * whatever else (the "trigger happy" ones).
 */
#define KEY_OK                  0x160
#define KEY_LIGHTS_TOGGLE       0x21e
#define BTN_DPAD_UP             0x220
#define BTN_DPAD_DOWN           0x221
#define BTN_DPAD_LEFT           0x222
#define BTN_DPAD_RIGHT          0x223
#define KEY_ALS_TOGGLE          0x230
#define KEY_KBDINPUTASSIST_CANCEL 0x265
#define BTN_TRIGGER_HAPPY       0x2c0
#define BTN_TRIGGER_HAPPY1      0x2c0
#define BTN_TRIGGER_HAPPY40     0x2e7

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
