/* Keyboard reports (USB HID boot keyboard: 8 modifier bits and up to 6 held keys) -> the game's
 * key codes (Windows virtual keys, as GameMaker uses). The Vita gives these for a paired
 * Bluetooth keyboard, or a USB one on a PS TV (main_vita.c). Nothing here needs the Vita, so it
 * is tested on the PC (hidkeys_test.c). */
#ifndef HIDKEYS_H
#define HIDKEYS_H
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

void input_set_key(int key, bool down);

/* usage (HID usage page 7) -> virtual key, 0: none */
static int hid_vk(int usage)
{
	static const uint8_t tab[0x65 - 0x28] = {
		13, 27, 8, 9, 32, 189, 187, 219, 221, 220, 222, 186, 222, 192, 188, 190, 191, 20,   /* 28 Enter .. 39 Caps Lock */
		112, 113, 114, 115, 116, 117, 118, 119, 120, 121, 122, 123,                         /* 3a F1 .. 45 F12 */
		44, 145, 19, 45, 36, 33, 46, 35, 34, 39, 37, 40, 38,                                /* 46 PrtSc .. 52 Up */
		144, 111, 106, 109, 107, 13,                                                        /* 53 Num Lock .. 58 keypad Enter */
		97, 98, 99, 100, 101, 102, 103, 104, 105, 96, 110, 226,                             /* 59 keypad 1 .. 64 the key by left Shift */
	};
	if (usage >= 0x04 && usage <= 0x1d) return 'A' + (usage - 0x04);
	if (usage >= 0x1e && usage <= 0x26) return '1' + (usage - 0x1e);
	if (usage == 0x27) return '0';
	if (usage >= 0x28 && usage <= 0x64) return tab[usage - 0x28];
	return 0;
}

typedef struct { bool down[256]; } HidKeys;   /* the keys this keyboard holds down */

/* one report: presses and releases what changed. mods: bit 0-7 = left Ctrl, Shift, Alt, GUI,
 * right Ctrl, Shift, Alt, GUI. */
static void hid_report(HidKeys *h, unsigned mods, const uint8_t keys[6])
{
	static const uint8_t mod_vk[8][2] = {   /* the side's own code and the common one */
		{ 162, 17 }, { 160, 16 }, { 164, 18 }, { 91, 0 }, { 163, 17 }, { 161, 16 }, { 165, 18 }, { 92, 0 },
	};
	bool now[256];
	for (int i = 0; i < 6; i++)
		if (keys[i] == 1)   /* too many keys held: the report says nothing about which */
			return;
	memset(now, 0, sizeof now);
	for (int i = 0; i < 8; i++)
		if (mods >> i & 1) {
			now[mod_vk[i][0]] = true;
			now[mod_vk[i][1]] = true;
		}
	for (int i = 0; i < 6; i++)
		now[hid_vk(keys[i])] = true;
	for (int k = 1; k < 256; k++)
		if (now[k] != h->down[k]) {
			h->down[k] = now[k];
			input_set_key(k, now[k]);
		}
}

static void hid_release_all(HidKeys *h)
{
	static const uint8_t none[6];
	hid_report(h, 0, none);
}
#endif
