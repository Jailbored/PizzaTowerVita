/* PC test of hidkeys.h: zig cc hidkeys_test.c -o hidkeys_test.exe && hidkeys_test.exe */
#include "hidkeys.h"
#include <stdio.h>

static char log_[4096];
void input_set_key(int key, bool down) { sprintf(log_ + strlen(log_), "%c%d ", down ? '+' : '-', key); }
static int bad;
static void want(const char *what, const char *s)
{
	bool ok = strcmp(log_, s) == 0;
	printf("%s %s: \"%s\"%s%s%s\n", ok ? "ok  " : "FAIL", what, log_, ok ? "" : " wanted \"", ok ? "" : s, ok ? "" : "\"");
	bad += !ok;
	log_[0] = 0;
}
#define R(m, ...) hid_report(&h, m, (uint8_t[6]){ __VA_ARGS__ })

int main(void)
{
	HidKeys h = { 0 };
	R(0, 0x50); want("left pressed", "+37 ");
	R(0, 0x50); want("still held", "");
	R(0, 0x50, 0x1d); want("Z too", "+90 ");
	R(0, 0x1d); want("left let go, Z moves up a slot", "-37 ");
	R(0x02, 0x1d); want("left shift", "+16 +160 ");
	R(0x22, 0x1d); want("right shift as well", "+161 ");
	R(0x20, 0x1d); want("left shift let go: shift still held", "-160 ");
	R(0x20, 1, 1, 1, 1, 1, 1); want("too many keys", "");
	R(0x08); want("GUI only", "-16 -90 +91 -161 ");
	hid_release_all(&h); want("disconnect", "-91 ");
	hid_release_all(&h); want("again", "");
	/* every usage against the codes GameMaker and Windows document */
	static const struct { int u, vk; } t[] = {
		{ 0x04, 'A' }, { 0x1d, 'Z' }, { 0x1e, '1' }, { 0x26, '9' }, { 0x27, '0' }, { 0x28, 13 }, { 0x29, 27 }, { 0x2a, 8 },
		{ 0x2b, 9 }, { 0x2c, 32 }, { 0x2d, 189 }, { 0x2e, 187 }, { 0x2f, 219 }, { 0x30, 221 }, { 0x31, 220 }, { 0x33, 186 },
		{ 0x34, 222 }, { 0x35, 192 }, { 0x36, 188 }, { 0x37, 190 }, { 0x38, 191 }, { 0x39, 20 }, { 0x3a, 112 }, { 0x45, 123 },
		{ 0x46, 44 }, { 0x47, 145 }, { 0x48, 19 }, { 0x49, 45 }, { 0x4a, 36 }, { 0x4b, 33 }, { 0x4c, 46 }, { 0x4d, 35 },
		{ 0x4e, 34 }, { 0x4f, 39 }, { 0x50, 37 }, { 0x51, 40 }, { 0x52, 38 }, { 0x53, 144 }, { 0x54, 111 }, { 0x55, 106 },
		{ 0x56, 109 }, { 0x57, 107 }, { 0x58, 13 }, { 0x59, 97 }, { 0x61, 105 }, { 0x62, 96 }, { 0x63, 110 }, { 0x64, 226 },
		{ 0, 0 }, { 2, 0 }, { 3, 0 }, { 0x65, 0 }, { 0xff, 0 },
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
		if (hid_vk(t[i].u) != t[i].vk) {
			printf("FAIL usage %02x: %d, wanted %d\n", t[i].u, hid_vk(t[i].u), t[i].vk);
			bad++;
		}
	printf("%s\n", bad ? "FAILED" : "all passed");
	return bad != 0;
}
