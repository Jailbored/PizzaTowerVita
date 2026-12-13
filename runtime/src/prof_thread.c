/* The sampling profiler's thread (prof.c), kept apart from gm.h (its value kinds clash with
 * windows.h). On the Vita it runs on core 1, next to the page loader, at a higher priority. */
#include <stdint.h>

void prof_sample_tick(void);   /* prof.c: one sample */
uint64_t plat_time_us(void);

static volatile int stop;

#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
static int sample_thread(SceSize args, void *argp)
{
	(void)args;
	(void)argp;
	while (!stop) {
		sceKernelDelayThread(200);
		prof_sample_tick();
	}
	return 0;
}
void prof_sample_thread_start(void)
{
	SceUID th = sceKernelCreateThread("pt_profsample", sample_thread, 80, 0x2000, 0, SCE_KERNEL_CPU_MASK_USER_1, NULL);
	if (th >= 0)
		sceKernelStartThread(th, 0, NULL);
}
#elif defined(_WIN32)
#include <windows.h>
static DWORD WINAPI sample_thread(LPVOID p)
{
	(void)p;
	while (!stop) {
		uint64_t t0 = plat_time_us();
		while (plat_time_us() - t0 < 200)
			;
		prof_sample_tick();
	}
	return 0;
}
void prof_sample_thread_start(void) { CreateThread(NULL, 0, sample_thread, NULL, 0, NULL); }
#else
#include <pthread.h>
#include <unistd.h>
static void *sample_thread(void *p)
{
	(void)p;
	while (!stop) {
		usleep(200);
		prof_sample_tick();
	}
	return NULL;
}
void prof_sample_thread_start(void)
{
	pthread_t t;
	pthread_create(&t, NULL, sample_thread, NULL);
}
#endif
