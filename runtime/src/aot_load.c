/* Hooks a code file made by ptconvert (the game's scripts compiled to native code, see
 * aot_api.h) into the VM, after checking it was made from this data.win. */
#include "aot_api.h"
#include "codefile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void vm_aot_set(const AotFn *fns, int n, const uint8_t *off);

uint32_t aot_code_hash(GameData *gd)
{
	uint32_t h = 2166136261u;
	for (int i = 0; i < gd->ncode; i++) {
		CodeEntry *e = &gd->code[i];
		uint32_t len = (uint32_t)(e->end - e->code);
		const uint8_t *p = (const uint8_t *)&len;
		for (int k = 0; k < 4; k++)
			h = (h ^ p[k]) * 16777619u;
		for (uint32_t k = 0; k < len && k < 64; k++)
			h = (h ^ e->code[k]) * 16777619u;
		for (const char *n = e->name; n && *n; n++)
			h = (h ^ (uint8_t)*n) * 16777619u;
	}
	return h;
}

/* the compiled code has variable ids and builtin variable numbers built in */
uint32_t aot_var_hash(GameData *gd)
{
	uint32_t h = 2166136261u;
	for (int i = 0; i < gd->nvars; i++) {
		int32_t k[2] = { gd->vars[i].var_id, gd->vars[i].builtin };
		const uint8_t *p = (const uint8_t *)k;
		for (int j = 0; j < 8; j++)
			h = (h ^ p[j]) * 16777619u;
	}
	return h;
}

/* PT_AOT_OFF (PC, for tracking down a difference): comma-separated code entry indices
 * or ranges (a-b), or name fragments, to keep in the interpreter */
static uint8_t *parse_off(GameData *gd, const char *spec)
{
	if (!spec || !*spec)
		return NULL;
	uint8_t *off = calloc(gd->ncode, 1);
	char buf[256];
	while (*spec) {
		size_t n = strcspn(spec, ",");
		if (n >= sizeof buf)
			n = sizeof buf - 1;
		memcpy(buf, spec, n);
		buf[n] = 0;
		spec += n + (spec[n] == ',');
		int a, b;
		if (sscanf(buf, "%d-%d", &a, &b) == 2) {
			for (int i = a; i <= b && i < gd->ncode; i++)
				if (i >= 0)
					off[i] = 1;
		} else if (sscanf(buf, "%d", &a) == 1 && buf[0] >= '0' && buf[0] <= '9') {
			if (a >= 0 && a < gd->ncode)
				off[a] = 1;
		} else {
			for (int i = 0; i < gd->ncode; i++)
				if (strstr(gd->code[i].name, buf))
					off[i] = 1;
		}
	}
	return off;
}

#ifdef AOT_STATIC
/* profiling builds link the generated code in directly (PT_CODE=static) */
extern const AotInfo pt_code_info;
#endif

/* checks one file's (or part's) AotInfo and copies its functions into fns */
static int take_info(GameData *gd, uint32_t datawin_size, const char *what, const AotInfo *info, AotFn *fns)
{
	if (!info || info->magic != AOT_MAGIC || info->abi != AOT_ABI_VERSION) {
		fprintf(stderr, "[aot] %s is not a code file for this version of the runtime\n", what);
		return -1;
	}
	if (info->ncode != gd->ncode || info->datawin_size != datawin_size || info->code_hash != aot_code_hash(gd) ||
	    info->var_hash != aot_var_hash(gd)) {
		fprintf(stderr, "[aot] %s was made from a different data.win; make it again with ptconvert\n", what);
		return -1;
	}
	int n = 0;
	for (int i = 0; i < info->nfns; i++) {
		int e = info->idx ? info->idx[i] : i;
		if (e >= 0 && e < gd->ncode && info->fns[i] && !fns[e]) {
			fns[e] = info->fns[i];
			n++;
		}
	}
	return n;
}

#ifdef PT_VITA
#include <psp2/kernel/sysmem.h>

/* pt.code on the Vita: AOT_PACK_MAGIC, the part count, then per part its offset and size
 * in the file; each part is an ELF loaded into its own VM block. Parts are ordered hottest
 * code first, so if the console runs out of memory the rest stays in the interpreter.
 * The blocks come out of the memory vitaGL claims at init, so main_vita.c calls
 * aot_preload before vglInitExtended; aot_load checks and hooks them in later, once
 * data.win is loaded. */
static CodeFile **pre_parts;
static int pre_n, pre_nparts;
static char pre_path[256];

static int free_user_kb(void)
{
	SceKernelFreeMemorySizeInfo fm;
	memset(&fm, 0, sizeof fm);
	fm.size = sizeof fm;
	return sceKernelGetFreeMemorySize(&fm) == 0 ? fm.size_user / 1024 : -1;
}

bool aot_preload(const char *path)
{
	char err[256];
	uint32_t len;
	snprintf(pre_path, sizeof pre_path, "%s", path);
	uint8_t *file = codefile_read(path, &len, err, sizeof err);
	if (!file) {
		fprintf(stderr, "[aot] %s not loaded: %s\n", path, err);
		return false;
	}
	const uint32_t *hdr = (const uint32_t *)file;
	if (len < 8 || hdr[0] != AOT_PACK_MAGIC || hdr[1] == 0 || hdr[1] > 1024 || 8 + hdr[1] * 8 > len) {
		fprintf(stderr, "[aot] %s is not a code file for this version of the runtime\n", path);
		free(file);
		return false;
	}
	int free_before = free_user_kb();
	pre_nparts = (int)hdr[1];
	pre_parts = calloc(pre_nparts, sizeof(CodeFile *));
	int failed = 0;
	for (int p = 0; p < pre_nparts; p++) {
		uint32_t off = hdr[2 + p * 2], size = hdr[3 + p * 2];
		if (off > len || size > len - off) {
			fprintf(stderr, "[aot] %s: part %d is damaged\n", path, p);
			continue;
		}
		CodeFile *cf = codefile_load_mem(file + off, size, err, sizeof err);
		if (!cf) {
			if (failed++ < 2)
				fprintf(stderr, "[aot] part %d (%u KB) not loaded: %s (%d KB free)\n", p, (unsigned)(size / 1024),
				        err, free_user_kb());
			continue;
		}
		pre_parts[p] = cf;
		pre_n++;
	}
	free(file);
	fprintf(stderr, "[aot] %d of %d parts loaded; free memory %d KB before, %d KB after\n", pre_n, pre_nparts,
	        free_before, free_user_kb());
	return pre_n > 0;
}

static int load_pack(GameData *gd, uint32_t datawin_size, const char *path, AotFn *fns)
{
	if (strcmp(path, pre_path) != 0)
		aot_preload(path);
	int total = 0, used = 0;
	for (int p = 0; p < pre_nparts; p++) {
		if (!pre_parts[p])
			continue;
		char what[300];
		snprintf(what, sizeof what, "%s part %d", path, p);
		int n = take_info(gd, datawin_size, what, codefile_sym(pre_parts[p], "pt_code_info"), fns);
		if (n < 0) {
			codefile_free(pre_parts[p]);
			pre_parts[p] = NULL;
			continue;
		}
		total += n;
		used++;
	}
	return used ? total : -1;
}
#endif

bool aot_load(GameData *gd, uint32_t datawin_size, const char *path)
{
	/* the table vm.c calls through; it stays for the life of the game */
	AotFn *fns = calloc(gd->ncode, sizeof(AotFn));
	int n;
#ifdef AOT_STATIC
	if (strcmp(path, "static") == 0) {
		n = take_info(gd, datawin_size, path, &pt_code_info, fns);
	} else
#endif
	{
#ifdef PT_VITA
		n = load_pack(gd, datawin_size, path, fns);
#else
		char err[256];
		CodeFile *cf = codefile_load(path, err, sizeof err);
		if (!cf) {
			fprintf(stderr, "[aot] %s not loaded: %s\n", path, err);
			free(fns);
			return false;
		}
		n = take_info(gd, datawin_size, path, codefile_sym(cf, "pt_code_info"), fns);
#endif
	}
	if (n < 0) {
		free(fns);
		return false;
	}
	uint8_t *off = parse_off(gd, getenv("PT_AOT_OFF"));
	vm_aot_set(fns, gd->ncode, off);
	fprintf(stderr, "[aot] %s: %d of %d code entries compiled\n", path, n, gd->ncode);
	return true;
}
