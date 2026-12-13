/* PC sampling profiler for the headless runner (Windows): PT_SAMPLE=<frame> starts it at
 * that frame; a second thread stops the main thread every ~100 us, records where it was,
 * and at the end prints the share of samples per runtime function (from the PDB) and per
 * compiled code entry (pt_code.dll, through the AOT table). Elsewhere it does nothing. */
#include <stdint.h>
/* (not gm.h: its value kinds clash with windows.h) */
typedef const char *(*CodeNameFn)(int code);
const void *vm_aot_any_fn(void);
int vm_aot_index_at(uintptr_t pc);
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void sampler_start(CodeNameFn names);
void sampler_report(void);

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>

static HANDLE main_thread, thr;
static CodeNameFn sgd;
static volatile LONG stop_flag;
static uint64_t *pcs;
static size_t npcs, cap;
static uint64_t (*stk)[3];   /* pc and two callers per sample, when PT_SAMPLE_CALLERS is set */
static size_t nstk, stkcap;
static int want_stk;

static DWORD WINAPI sample_loop(void *arg)
{
	(void)arg;
	LARGE_INTEGER f, t0, t;
	QueryPerformanceFrequency(&f);
	long long interval = f.QuadPart / 10000;
	while (!stop_flag) {
		QueryPerformanceCounter(&t0);
		do
			QueryPerformanceCounter(&t);
		while (t.QuadPart - t0.QuadPart < interval && !stop_flag);
		if (SuspendThread(main_thread) == (DWORD)-1)
			continue;
		CONTEXT c;
		memset(&c, 0, sizeof c);
		c.ContextFlags = want_stk ? CONTEXT_FULL : CONTEXT_CONTROL;
		BOOL ok = GetThreadContext(main_thread, &c);
		uint64_t st[3] = { ok ? c.Rip : 0, 0, 0 };
		if (ok && want_stk) {
			CONTEXT u = c;
			for (int k = 1; k < 3; k++) {
				DWORD64 base = 0;
				PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(u.Rip, &base, NULL);
				if (fe) {
					void *hd = NULL;
					DWORD64 ef = 0;
					RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, u.Rip, fe, &u, &hd, &ef, NULL);
				} else {   /* leaf: return address on top of the stack */
					u.Rip = *(DWORD64 *)u.Rsp;
					u.Rsp += 8;
				}
				st[k] = u.Rip;
			}
		}
		ResumeThread(main_thread);   /* no allocation while it is stopped (heap lock) */
		if (!ok)
			continue;
		if (want_stk) {
			if (nstk == stkcap) {
				stkcap = stkcap ? stkcap * 2 : 65536;
				stk = realloc(stk, stkcap * sizeof *stk);
			}
			memcpy(stk[nstk++], st, sizeof st);
		}
		if (npcs == cap) {
			cap = cap ? cap * 2 : 65536;
			pcs = realloc(pcs, cap * sizeof *pcs);
		}
		pcs[npcs++] = c.Rip;
	}
	return 0;
}

void sampler_start(CodeNameFn gd)
{
	if (thr)
		return;
	sgd = gd;
	want_stk = getenv("PT_SAMPLE_CALLERS") != NULL;
	DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &main_thread, 0, FALSE,
	                DUPLICATE_SAME_ACCESS);
	thr = CreateThread(NULL, 0, sample_loop, NULL, 0, NULL);
	fprintf(stderr, "[sample] started\n");
}

typedef struct { const char *name; size_t n; } Bucket;

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}
static int cmp_name(const void *a, const void *b) { return strcmp(((const Bucket *)a)->name, ((const Bucket *)b)->name); }
static int cmp_n(const void *a, const void *b)
{
	size_t x = ((const Bucket *)a)->n, y = ((const Bucket *)b)->n;
	return x < y ? 1 : x > y ? -1 : 0;
}

static const char *name_of(HANDLE proc, uint64_t pc, HMODULE aot_mod)
{
	static char buf[600];
	HMODULE mod = NULL;
	GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                   (LPCSTR)(uintptr_t)pc, &mod);
	if (aot_mod && mod == aot_mod) {
		int c = vm_aot_index_at((uintptr_t)pc);
		snprintf(buf, sizeof buf, "[code] %s", c >= 0 && sgd ? sgd(c) : "?");
		return buf;
	}
	char symbuf[sizeof(SYMBOL_INFO) + 256];
	SYMBOL_INFO *si = (SYMBOL_INFO *)symbuf;
	memset(symbuf, 0, sizeof symbuf);
	si->SizeOfStruct = sizeof(SYMBOL_INFO);
	si->MaxNameLen = 255;
	DWORD64 disp = 0;
	char modname[MAX_PATH] = "?";
	if (mod) {
		GetModuleFileNameA(mod, modname, sizeof modname);
		char *s = strrchr(modname, '\\');
		if (s)
			memmove(modname, s + 1, strlen(s));
	}
	if (SymFromAddr(proc, pc, &disp, si))
		snprintf(buf, sizeof buf, "%s!%s", modname, si->Name);
	else
		snprintf(buf, sizeof buf, "%s!?", modname);
	return buf;
}

void sampler_report(void)
{
	if (!thr)
		return;
	InterlockedExchange(&stop_flag, 1);
	WaitForSingleObject(thr, INFINITE);
	thr = NULL;
	HANDLE proc = GetCurrentProcess();
	SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
	char dir[MAX_PATH];
	GetModuleFileNameA(NULL, dir, sizeof dir);
	char *slash = strrchr(dir, '\\');
	if (slash)
		*slash = 0;
	if (!SymInitialize(proc, dir, TRUE))
		fprintf(stderr, "[sample] SymInitialize failed (%lu)\n", GetLastError());
	HMODULE aot_mod = NULL;
	const void *any = vm_aot_any_fn();
	if (any)
		GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		                   (LPCSTR)any, &aot_mod);
	qsort(pcs, npcs, sizeof *pcs, cmp_u64);
	/* PT_SAMPLE_LINES=<function>: samples per source line inside that runtime function */
	const char *lf = getenv("PT_SAMPLE_LINES");
	if (lf) {
		DWORD lines[1 << 14] = { 0 };
		size_t tot = 0;
		for (size_t i = 0; i < npcs; i++) {
			char symbuf[sizeof(SYMBOL_INFO) + 256];
			SYMBOL_INFO *si = (SYMBOL_INFO *)symbuf;
			memset(symbuf, 0, sizeof symbuf);
			si->SizeOfStruct = sizeof(SYMBOL_INFO);
			si->MaxNameLen = 255;
			DWORD64 d64 = 0;
			if (!SymFromAddr(proc, pcs[i], &d64, si) || strcmp(si->Name, lf))
				continue;
			IMAGEHLP_LINE64 ln;
			memset(&ln, 0, sizeof ln);
			ln.SizeOfStruct = sizeof ln;
			DWORD d = 0;
			if (SymGetLineFromAddr64(proc, pcs[i], &d, &ln) && ln.LineNumber < (1 << 14)) {
				lines[ln.LineNumber]++;
				tot++;
			}
		}
		for (int l = 0; l < (1 << 14); l++)
			if (lines[l] * 200 >= tot && tot)
				fprintf(stderr, "[sample] %s line %d: %.1f%% of its samples\n", lf, l, 100.0 * lines[l] / tot);
	}
	Bucket *b = NULL;
	size_t nb = 0, bcap = 0, in_code = 0;
	for (size_t i = 0; i < npcs;) {
		size_t j = i;
		while (j < npcs && pcs[j] == pcs[i])
			j++;
		if (nb == bcap) {
			bcap = bcap ? bcap * 2 : 1024;
			b = realloc(b, bcap * sizeof *b);
		}
		const char *n = name_of(proc, pcs[i], aot_mod);
		if (!strncmp(n, "[code]", 6))
			in_code += j - i;
		b[nb++] = (Bucket){ strdup(n), j - i };
		i = j;
	}
	qsort(b, nb, sizeof *b, cmp_name);
	size_t m = 0;
	for (size_t i = 0; i < nb; i++) {
		if (m && !strcmp(b[m - 1].name, b[i].name))
			b[m - 1].n += b[i].n;
		else
			b[m++] = b[i];
	}
	qsort(b, m, sizeof *b, cmp_n);
	const char *cf = getenv("PT_SAMPLE_CALLERS");
	if (cf && nstk) {
		Bucket *cb = malloc(nstk * sizeof *cb);
		size_t ncb = 0, tot = 0;
		for (size_t i = 0; i < nstk; i++) {
			char n0[600];
			snprintf(n0, sizeof n0, "%s", name_of(proc, stk[i][0], aot_mod));
			char n1[600];
			snprintf(n1, sizeof n1, "%s", name_of(proc, stk[i][1], aot_mod));
			/* "@name": samples whose caller matches (what that function's callees cost) */
			if (cf[0] == '@' ? !strstr(n1, cf + 1) && !strstr(n0, cf + 1) : !strstr(n0, cf))
				continue;
			char line[1300];
			snprintf(line, sizeof line, "%s <- %s <- %s", n0, n1, name_of(proc, stk[i][2], aot_mod));
			cb[ncb++] = (Bucket){ strdup(line), 1 };
			tot++;
		}
		qsort(cb, ncb, sizeof *cb, cmp_name);
		size_t cm = 0;
		for (size_t i = 0; i < ncb; i++) {
			if (cm && !strcmp(cb[cm - 1].name, cb[i].name))
				cb[cm - 1].n++;
			else
				cb[cm++] = cb[i];
		}
		qsort(cb, cm, sizeof *cb, cmp_n);
		fprintf(stderr, "[sample] callers of *%s* (%zu samples, %.1f%% of all):\n", cf, tot, 100.0 * tot / nstk);
		for (size_t i = 0; i < cm && i < 40; i++)
			fprintf(stderr, "[sample]   %5.1f%%  %s\n", 100.0 * cb[i].n / nstk, cb[i].name);
	}
	fprintf(stderr, "[sample] %zu samples, %.1f%% in compiled code\n", npcs, npcs ? 100.0 * in_code / npcs : 0);
	int limit = getenv("PT_SAMPLE_TOP") ? atoi(getenv("PT_SAMPLE_TOP")) : 60;
	for (size_t i = 0; i < m && (int)i < limit; i++)
		fprintf(stderr, "[sample] %5.1f%%  %s\n", 100.0 * b[i].n / npcs, b[i].name);
}

/* crash report: where a fault happened, with a short stack (runtime functions from the PDB) */
static LONG WINAPI on_crash(EXCEPTION_POINTERS *ep)
{
	HANDLE proc = GetCurrentProcess();
	SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
	SymInitialize(proc, NULL, TRUE);
	fprintf(stderr, "[crash] exception 0x%08lx at %p\n", ep->ExceptionRecord->ExceptionCode,
	        ep->ExceptionRecord->ExceptionAddress);
	CONTEXT c = *ep->ContextRecord;
	STACKFRAME64 sf;
	memset(&sf, 0, sizeof sf);
	sf.AddrPC.Offset = c.Rip;
	sf.AddrPC.Mode = AddrModeFlat;
	sf.AddrFrame.Offset = c.Rbp;
	sf.AddrFrame.Mode = AddrModeFlat;
	sf.AddrStack.Offset = c.Rsp;
	sf.AddrStack.Mode = AddrModeFlat;
	for (int i = 0; i < 16; i++) {
		if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, GetCurrentThread(), &sf, &c, NULL,
		                 SymFunctionTableAccess64, SymGetModuleBase64, NULL) || !sf.AddrPC.Offset)
			break;
		char buf[sizeof(SYMBOL_INFO) + 256];
		SYMBOL_INFO *si = (SYMBOL_INFO *)buf;
		si->SizeOfStruct = sizeof(SYMBOL_INFO);
		si->MaxNameLen = 255;
		DWORD64 d64 = 0;
		DWORD d = 0;
		IMAGEHLP_LINE64 ln;
		memset(&ln, 0, sizeof ln);
		ln.SizeOfStruct = sizeof ln;
		const char *nm = SymFromAddr(proc, sf.AddrPC.Offset, &d64, si) ? si->Name : "?";
		if (SymGetLineFromAddr64(proc, sf.AddrPC.Offset, &d, &ln))
			fprintf(stderr, "[crash]   %s (%s:%lu)\n", nm, ln.FileName, ln.LineNumber);
		else
			fprintf(stderr, "[crash]   %s\n", nm);
	}
	fflush(stderr);
	return EXCEPTION_EXECUTE_HANDLER;
}

void sampler_crash_handler(void) { SetUnhandledExceptionFilter(on_crash); }

#else
void sampler_start(CodeNameFn gd) { (void)gd; }
void sampler_report(void) {}
void sampler_crash_handler(void) {}
#endif
