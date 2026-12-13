#ifndef CODE_H
#define CODE_H
#include <stdbool.h>
#include <stddef.h>

typedef struct { char *p; size_t n; } Blob;

/* the only data.win the port works with (layout.txt) */
extern size_t code_win_size;
extern char code_win_sha[65];

bool code_setup(const char *files, char *err, size_t errn);   /* files: the folder of that name */
/* makes pt.code from the game loaded with game_load (translate.h), in the work folder; once only */
bool code_make(Blob *out, char *err, size_t errn);
double code_progress(void);   /* 0 to 1 */
void code_stop(void);         /* stops the compilers: code_make returns false */
#endif
