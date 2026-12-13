/* What the builder program needs from the system: Windows, Linux and macOS (plat.c). Paths are
 * UTF-8. The program works inside its own temporary folder, so most names are relative. */
#ifndef PLAT_H
#define PLAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

/* closing: called when the window is closed or Ctrl+C pressed. The arguments become UTF-8. */
void plat_start(int *argc, char ***argv, void (*closing)(void));
bool plat_program_dir(char *out, size_t n);   /* the folder the program is in */
char *plat_read(const char *path, size_t *len);   /* a whole file, zero-terminated; NULL if it cannot be read */
bool plat_exists(const char *path);
bool plat_is_dir(const char *path);
double plat_size(const char *path);      /* of a file; -1 if there is none */
FILE *plat_fopen(const char *path, const char *mode);
bool plat_flush(FILE *f);                /* until it is really on the disk or card */
bool plat_mkdir(const char *path);       /* true if it is there now */
void plat_delete(const char *path);
void plat_list(const char *dir, void (*fn)(void *user, const char *name, bool is_dir), void *user);
double plat_disk_free(const char *dir);  /* in bytes */

/* the system's window for choosing a folder: 1 chosen, 0 cancelled, -1 there is none */
int plat_pick_folder(const char *title, char *out, size_t n);
bool plat_steam_dir(int i, char *out, size_t n);   /* the i-th place Steam may be in; false: no more */
bool plat_read_line(char *out, size_t n);          /* what the user types; false: no console */
void plat_busy(bool on);                 /* keep the computer from going to sleep */

/* makes the temporary work folder, empty, and goes into it; its full path in out */
bool plat_work_dir(char *out, size_t n);
void plat_work_clear(void);    /* deletes what is in it */
void plat_work_leave(void);    /* and the folder itself */

int plat_cpus(void);
double plat_ram_gb(void);
void plat_setenv(const char *name, const char *value);
void plat_sleep(int ms);
double plat_seconds(void);

/* runs a program (argv[0] = its path) at low priority, its messages into the file log;
 * returns its exit code, -1 if it did not start */
int plat_run(char *const *argv, const char *log);
void plat_kill_all(void);      /* stops everything plat_run started */

typedef void (*PlatFn)(void *arg);
typedef struct PlatThread PlatThread;
PlatThread *plat_thread(PlatFn fn, void *arg);
void plat_join(PlatThread *t);
void plat_lock(void);          /* one lock for the whole program */
void plat_unlock(void);

#endif
