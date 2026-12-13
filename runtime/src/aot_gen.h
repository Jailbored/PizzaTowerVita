/* AOT translator (aot_gen.c), used by ptconvert */
#ifndef AOT_GEN_H
#define AOT_GEN_H

#include "gm.h"

typedef struct AotStats {
	int translated, skipped;
	int map_locals;             /* translated, but locals left in the frame map */
	bool verbose;              /* list every entry left to the interpreter */
} AotStats;

/* hands over the C of each code entry (function cN, N = the entry) as it is translated; the
 * sink returns false to stop. False if it did. */
typedef bool (*AotSink)(void *user, int code, const char *c, size_t n);
bool aot_translate(GameData *gd, AotSink sink, void *user, AotStats *st);
/* the "#define AOT_INFO_HEAD ..." line that a table of functions (AotInfo) starts with */
void aot_info_head(GameData *gd, uint32_t datawin_size, char *out, size_t n);

/* writes aot_000.c .. and aot_table.c into dir */
bool aot_generate(GameData *gd, uint32_t datawin_size, const char *dir, int file_bytes, AotStats *st);
uint32_t aot_code_hash(GameData *gd);

#endif
