/* Code files: the game's scripts compiled to native code by ptconvert (see codefile.c). */
#ifndef CODEFILE_H
#define CODEFILE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct CodeFile CodeFile;

/* NULL on failure, with the reason in err */
CodeFile *codefile_load(const char *path, char *err, int errn);
/* the whole file in malloc'd memory */
uint8_t *codefile_read(const char *path, uint32_t *len, char *err, int errn);
#ifdef PT_VITA
/* an ELF image already in memory (the caller keeps ownership of it) */
CodeFile *codefile_load_mem(const uint8_t *file, uint32_t len, char *err, int errn);
#endif
void *codefile_sym(CodeFile *cf, const char *name);
void codefile_free(CodeFile *cf);
void codefile_info(CodeFile *cf, void **base, unsigned *size);

#endif
