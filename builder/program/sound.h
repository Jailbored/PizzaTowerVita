#ifndef SOUND_H
#define SOUND_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* makes pt.snd in the file out from the game's Master.bank, sfx.bank and music.bank (in this
 * order). info: files/sound.txt. False: why is in err. Call it once only. */
bool sound_make(const uint8_t *const bank[3], const size_t size[3], const char *info, const char *out,
                char *err, size_t errn);
#endif
