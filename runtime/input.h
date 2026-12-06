// Host input sampling (runtime/input.c, with input_win.c or input_sdl.c): SDL3 gamepad and the keyboard as one Switch npad.
#pragma once
#include <stddef.h>
#include <stdint.h>

// Bits of libnx HidNpadButton (A=0 B=1 X=2 Y=3 StickL=4 StickR=5 L=6 R=7 ZL=8 ZR=9 Plus=10 Minus=11 Left=12 Up=13 Right=14
// Down=15) and the stick directions (StickLLeft..Down 16-19, StickRLeft..Down 20-23, derived from the sticks).
// Sticks are -32767..32767, up is +y. REKARINA_INPUT=none reports no input. Callable from any thread.
void input_poll(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
// 1 when keyboard and mouse are the device the player used last, 0 when the gamepad is: what is shown for pointing
// (menu_cursor.c shows the pointer in the game's menus only for the keyboard and mouse)
int input_kbm_last(void);
// OoT, patch set dash: 1 while the dash on an input of its own (REKARINA_STICK_DASH: the left stick's press, the dash
// key) wants the hero to dash; runtime/oot_dash.c gives the hero the game's dash input then (input.c dash_apply).
// Any thread.
int input_dash_wanted(void);
// Direct mouse input is consumed by the game's camera-input update, after its stick response. While that update
// accepts camera input, the HID right stick contains only the controller and keyboard. Selectors route mouse input
// separately: a persistent radial cursor for the ability wheel, discrete steps for horizontal quick lists.
int input_direct_mouse_active(void);
int input_direct_mouse_enabled(void);
// A radial selector uses a persistent virtual cursor while its opening button is held.
void input_direct_mouse_radial(int32_t dx, int32_t dy, float sensitivity, float cursor[2], int32_t out[2]);
// Horizontal quick selectors receive short, separated steps instead of a latched radial-cursor direction.
typedef struct { float distance; uint64_t pulse_until, neutral_until; int direction; } InputMouseRow;
void input_direct_mouse_row(int32_t dx, float sensitivity, uint64_t now, InputMouseRow *row, int32_t out[2]);
int input_direct_mouse_selector_active(void);
// OoT: the camera update runs but the direct mouse cannot turn its camera (swimming): the HID stick takes the mouse
// through the game's curve at the direct mouse's speed (input_mouse_stick_curved). deg_per_count: the direct turn.
int input_direct_mouse_stick_curve(double *deg_per_count, double *full_deg_s);
// Consume direct mouse counts, including one-shot MOUSE events from an input script. enabled=0 discards scripted
// counts while leaving the real mouse for menu input. Live counts require cursor capture and foreground focus.
void input_direct_mouse_sample(int enabled, int32_t *dx, int32_t *dy);
// menu_cursor.c: the pointer in the game's menus (1.4.3). poll: once per pad read, adds a click's A or B; pointer: a
// menu has the pointer, so the mouse camera's capture is released
void menu_cursor_poll(uint64_t *buttons);
int menu_cursor_pointer(void);
// The same for host UI (the text entry): never blocked. input_block(1) while a text entry is open: input_poll then
// reports nothing; input_block(0) when it closes: nothing until all buttons and stick directions are released.
void input_poll_ui(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
void input_block(int on);
// The in-game menu (ui/menu.h): input_menu(1) when it opens (input_poll reports nothing, the cursor is released), (0) when
// it closes (nothing until every button and stick direction is released). Independent of input_block.
void input_menu(int open);
// The gamepad alone, for the menu: Switch button bits and the left stick (up +y). 0 without a connected gamepad.
// Minus+Plus combo and the neutral pad while the menu is open (input_map.c, window-system free): *held is the caller's memory
// of the combo, sticks are lx, ly, rx, ry. Returns 1 in the poll where the combo goes down (toggle the menu once).
int input_menu_gate(int *held, int menu_open, uint64_t *buttons, int32_t sticks[4]);
int input_overlay_gate(int *held, uint64_t *buttons, uint64_t pad);   // the pad's L3+R3: 1 in the poll both go down
int input_pad_read(uint64_t *buttons, int32_t *lx, int32_t *ly);
// The gamepad layout in effect (PAD_LAYOUT_*, input_map.h; REKARINA_PAD_LAYOUT, live); -1 without a gamepad. Any thread.
int input_pad_layout(void);
// How far the open gamepad's left (pct[0]) and right (pct[1]) sticks are from the centre now, in percent of full
// deflection, before the dead zone: the menu shows it on the dead zone rows, so a drifting stick's resting value can be
// read off. 0 (and both 0) without a connected gamepad. Any thread.
int input_pad_stick_percent(double pct[2]);
// The read gamepad's inputs by position (pd[PAD_*], input_map.h: PAD_COUNT entries), its six axes as SDL gives them (left
// x, y, right x, y, left and right trigger; y grows downwards) and its name, for the menu's controller picture; 0 and
// nothing written without a gamepad.
int input_pad_snapshot(uint8_t *pd, int16_t ax[6], char *name, size_t n);
// The label on a face button of the open gamepad (input_map.h PAD_SOUTH..PAD_NORTH, as SDL reports it); PAD_LABEL_NONE for another
// button, an unknown label or no gamepad. Any thread.
enum { PAD_LABEL_NONE, PAD_LABEL_A, PAD_LABEL_B, PAD_LABEL_X, PAD_LABEL_Y, PAD_LABEL_CROSS, PAD_LABEL_CIRCLE,
       PAD_LABEL_SQUARE, PAD_LABEL_TRIANGLE };
int input_pad_label(int pad);
// The kind of labels the open gamepad has, as input_map.h PROMPTS_*: PROMPTS_PS (shapes), PROMPTS_NINTENDO (A on the
// east button) or PROMPTS_XBOX (any other: A at the bottom, or labels SDL does not know); -1 without a gamepad. Any thread.
int input_pad_family(void);
// The System page's controller picture (input_map.h PAD_PIC_*) of the gamepad read last, kept when it goes away; -1
// before any gamepad. Any thread.
int input_pad_picture(void);
// 1 when the gamepad is the device the player pressed something on last, 0 for the keyboard and mouse: a button press
// or a stick pushed past 60 % on the pad, a key or mouse button the game binds (or Esc) on the other side. Mouse motion
// does not count (a Steam Deck's trackpad as a mouse keeps the pad), and the other device takes over only after
// staying the newest for 0.4 s. Before any press, 1 while a gamepad is connected. Any thread.
int input_pad_in_use(void);
// The folder of button prompts the settings ask for now (input_map.h input_prompts_folder of REKARINA_PROMPTS and
// REKARINA_PAD_LAYOUT; unset REKARINA_PROMPTS is the settings table's default). REKARINA_PROMPTS = auto: the set of the device in
// use (input_pad_in_use, input_pad_family) for the layout in effect (input_prompts_device_folder), the keyboard's
// romfs-patches-pc only where the setup wrote it; before input has started, the Xbox guess of input_prompts_folder.
// NULL is the game's own prompts. Any thread.
const char *input_prompts_wanted(void);
// REKARINA_PROMPTS (or the table's default) is auto.
int input_prompts_auto(void);
// The menu's remapping rows (Controls tab). input_map_snapshot copies the tables in effect (after any changed REKARINA_BIND_* line).
// input_capture polls the keys, the mouse buttons and the gamepad for a press: reset 1 takes what is held now as the
// start (a held key counts once released and pressed again) and returns NONE; then it returns KEY or PAD with *id the
// key or pad id (input_map.h) pressed since the last call, or CANCEL for Esc. Keys count only while the game window is in front.
enum { INPUT_CAPTURE_NONE, INPUT_CAPTURE_KEY, INPUT_CAPTURE_PAD, INPUT_CAPTURE_CANCEL };
struct InputMap;   // input_map.h (not included here: swkbd_win.c has button names of its own)
void input_map_snapshot(struct InputMap *m);
int input_capture(int reset, int *id);
// The character on a punctuation key (KEY_MINUS..KEY_GRAVE) in the keyboard layout in use, 0 for another key.
uint32_t input_key_char(int key);
// F8, the flight recorder's key (no KEY_ id), held while the game window is in front.
int input_flight_key(void);
// Fast forward's hold (frame_rate.c): how = a key id (input_map.h KEY_*), counted with the game window in front, or
// INPUT_FF_TRIGGERS, the gamepad's two triggers together; 0 off. Never while the menu or a text entry has the input.
#define INPUT_FF_TRIGGERS (-1)
int input_fast_forward_held(int how);

// Mouse camera and cursor (input_win.c, Win32 window thread). The window procedure calls input_window_msg first for raw
// mouse input, cursor hiding and confinement; it returns 1 with *res set when the message is handled. input_cursor_suspend(1)
// releases the cursor around an F11 window change, (0) captures it again once the client area has its new size.
void input_cursor_suspend(int on);
int input_cursor_released(void);   // Esc or a non-client activation released the cursor (probe)

// One side of the game's HD rumble (nn::hid::VibrationValue): a low and a high band, each an amplitude (0..1) at a
// frequency (Hz). Neutral is {0, 160, 0, 320}.
typedef struct { float amp_low, freq_low, amp_high, freq_high; } InputVibration;
// Rumble on the open gamepad for ms milliseconds: low (heavy, left) and high (light, right) motor 0..65535 for
// SDL_RumbleGamepad, and hd (NULL: none) the game's left and right sides as they are to be felt, strength and curve
// applied, which a Switch Pro Controller or Joy-Con plays as they are (input.c hd_send). 1 if a gamepad with rumble took
// it. Callable from any thread.
int input_rumble(uint16_t low, uint16_t high, const InputVibration hd[2], uint32_t ms);
// The open gamepad takes the game's two bands per side (a Switch Pro Controller or Joy-Con that has not refused them):
// ov_input.c then also sends a change of the bands alone. Any thread.
int input_rumble_hd(void);
// One side in the four bytes of the Switch controllers' rumble data (input.c, the format in its comment). Pure.
void input_hd_rumble_encode(const InputVibration *v, uint8_t out[4]);
// Motor value for a normalised amplitude: pow(a, curve) * strength, saturated to 0..65535. Pure.
uint16_t rumble_motor(float a, float curve, float strength);
// REKARINA_RUMBLE_TRIGGERS=1: input_rumble also drives the impulse triggers (Xbox) with the high motor's value.
int input_rumble_triggers_enabled(void);
// REKARINA_VIBRATION (the menu's Vibration row, live): auto plays the game's vibration through RenHDrum where it can
// (renhdrum.dll beside the game, rumble_rh.c: a DualSense's voice coils, an Xbox pad's four motors, a Switch
// controller's HD rumble), else as before (a Switch pad its own HD rumble, every other pad its two motors); basic:
// every pad's two motors; off: nothing. Any thread.
enum { VIB_AUTO, VIB_BASIC, VIB_OFF };
int input_vibration_mode(void);
// One side (0 left, 1 right) of the game's vibration as the game sent it, no curve or strength applied, for RenHDrum's
// backends (rumble_rh.c rh_feed). Any thread.
void input_vibration_feed(int side, const InputVibration *v);
// The gamepad the game reads is a DualSense (the menu's DualSense extras row). Any thread.
int input_pad_dualsense(void);

// Motion (REKARINA_MOTION=0 turns it off, live). input_motion_start starts the sensor thread once: every 4 ms it reads the
// gamepad's gyro and accelerometer (when it has them) and feeds motion_global(). Callable from any thread.
void input_motion_start(void);
// REKARINA_MOTION is not "0" (a live setting: read again when cfg_version changes). Off: the sensor reads at rest.
int input_motion_enabled(void);
// SDL sensor values (accelerometer m/s^2, gyro rad/s, SDL gamepad axes) to the Switch controller frame motion_feed
// takes (acceleration in G as gravity reads, rotation rad/s). The mapping is documented in input_win.c.
void input_motion_axes(const float sdl_acc[3], const float sdl_gyro[3], double acc_g[3], double gyro[3]);

// motion_fusion.c: nn::hid::SixAxisSensorState and the sensor fusion that produces it.
typedef struct {
    int64_t delta_ns, sampling;
    float acc[3], gyro[3], angle[3], dir[9];   // G, revolutions/s, revolutions, controller axes in the reference frame
    uint32_t attributes, reserved;             // bit 0 connected
} MotionState;
_Static_assert(sizeof(MotionState) == 0x60, "SixAxisSensorState ABI");
typedef struct MotionFusion MotionFusion;
MotionFusion *motion_new(void);
MotionFusion *motion_global(void);   // the gamepad's, fed by input_win.c
void motion_feed(MotionFusion *m, const double acc_g[3], const double gyro_rad_s[3], uint64_t now_ns);
int motion_read(MotionFusion *m, MotionState *out, int max, uint64_t now_ns);   // newest first; 0 = none in 200 ms
void motion_restart(MotionFusion *m);   // angle and direction start over at the next sample
// The gyro's resting bias (motion_fusion.c): measured by the Calibrate gyro row with the controller lying still and
// taken off every sample while REKARINA_GYRO_CALIBRATION is on (live, default 1); one per controller in rekarina.ini.
enum { MOTION_CALIB_NONE, MOTION_CALIB_COLLECTING, MOTION_CALIB_DONE, MOTION_CALIB_FAILED, MOTION_CALIB_MOVED };
int motion_calibration_enabled(void);
void motion_calibrate_start(MotionFusion *m, const char *pad_id, uint64_t now_ns);   // collecting from the next sample
void motion_bias_set(MotionFusion *m, const double *bias);   // a controller's saved bias, NULL none (a new controller)
int motion_calib_poll(MotionFusion *m, uint64_t now_ns, double bias[3]);   // MOTION_CALIB_*, ends a stalled attempt
// The gyro_bias line of rekarina.ini: "<id> <x> <y> <z>; ..." newest first. lookup: 1 found (out set), 0 none, -1 the
// entry is damaged; store: list with id's entry put first (replacing an older one), into out.
int motion_bias_lookup(const char *list, const char *id, double out[3]);
void motion_bias_store(const char *list, const char *id, const double b[3], char *out, size_t cap);
// The Controls tab's Calibrate gyro row: start an attempt on the gamepad read now (nothing without one with sensors,
// or with the switch off), and the row's state (MOTION_CALIB_*) with the controller's name.
void input_motion_calibrate(void);
int input_motion_calib_state(char *pad_name, size_t cap);
int input_motion_calib_ready(void);   // the gamepad read now has a gyro, set up by the gamepad thread
