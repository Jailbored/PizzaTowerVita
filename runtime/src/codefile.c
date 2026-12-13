/* Loads a code file: the game's scripts compiled to native code on the player's PC
 * (ptconvert), so the shared VPK itself holds nothing from the game.
 *
 * On the Vita the file is a small ARM ELF shared object, linked without imports: the
 * code reaches the runtime only through a table of function pointers it is handed.
 * It is copied into memory from sceKernelAllocMemBlockForVM (writable while the VM
 * domain is open, executable but read-only once it is closed; needs unsafe homebrew),
 * its own relocations are applied, and symbols are looked up in its .dynsym.
 * Console-tested 2026-12-08: code, calls back, doubles, 64-bit division, jump and
 * pointer tables all fine; a write to the file's own data crashed, so such files are refused.
 */
#include "codefile.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint8_t *codefile_read(const char *path, uint32_t *len_out, char *err, int errn)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		snprintf(err, errn, "cannot open the file");
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *file = len > 0 ? malloc(len) : NULL;
	if (!file || fread(file, 1, len, f) != (size_t)len) {
		fclose(f);
		free(file);
		snprintf(err, errn, "cannot read the file");
		return NULL;
	}
	fclose(f);
	*len_out = (uint32_t)len;
	return file;
}

#ifdef PT_VITA
#include <psp2/kernel/sysmem.h>

typedef struct {
	uint8_t ident[16];
	uint16_t type, machine;
	uint32_t version, entry, phoff, shoff, flags;
	uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Ehdr;

typedef struct {
	uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
} Phdr;

typedef struct {
	uint32_t name, value, size;
	uint8_t info, other;
	uint16_t shndx;
} Sym;

enum { PT_LOAD_ = 1, PT_DYNAMIC_ = 2, PT_GNU_RELRO_ = 0x6474e552 };
enum { DT_NULL_ = 0, DT_PLTRELSZ_ = 2, DT_HASH_ = 4, DT_STRTAB_ = 5, DT_SYMTAB_ = 6, DT_REL_ = 17,
       DT_RELSZ_ = 18, DT_JMPREL_ = 23 };
enum { R_ARM_NONE_ = 0, R_ARM_ABS32_ = 2, R_ARM_GLOB_DAT_ = 21, R_ARM_JUMP_SLOT_ = 22, R_ARM_RELATIVE_ = 23 };

struct CodeFile {
	SceUID block;
	uint8_t *base;
	uint32_t size;
	const Sym *syms;
	uint32_t nsyms;
	const char *strs;
};

static void set_err(char *err, int n, const char *msg)
{
	if (err && n > 0)
		snprintf(err, n, "%s", msg);
}

static bool apply_rel(CodeFile *cf, uint32_t off, uint32_t size, char *err, int errn)
{
	const uint32_t *r = (const uint32_t *)(cf->base + off);
	for (uint32_t i = 0; i < size / 8; i++) {
		uint32_t where = r[i * 2], info = r[i * 2 + 1];
		uint32_t type = info & 0xff, si = info >> 8;
		if (where + 4 > cf->size) {
			set_err(err, errn, "relocation outside the image");
			return false;
		}
		uint32_t *p = (uint32_t *)(cf->base + where);
		uint32_t s = 0;
		if (type != R_ARM_RELATIVE_ && type != R_ARM_NONE_) {
			if (si >= cf->nsyms || cf->syms[si].shndx == 0) {
				snprintf(err, errn, "import of %s (the code file must not import anything)",
				         si < cf->nsyms ? cf->strs + cf->syms[si].name : "?");
				return false;
			}
			s = (uint32_t)(uintptr_t)cf->base + cf->syms[si].value;
		}
		switch (type) {
		case R_ARM_NONE_: break;
		case R_ARM_RELATIVE_: *p += (uint32_t)(uintptr_t)cf->base; break;
		case R_ARM_ABS32_: *p += s; break;
		case R_ARM_GLOB_DAT_: case R_ARM_JUMP_SLOT_: *p = s; break;
		default:
			snprintf(err, errn, "relocation type %u not supported", (unsigned)type);
			return false;
		}
	}
	return true;
}

CodeFile *codefile_load(const char *path, char *err, int errn)
{
	uint32_t len;
	uint8_t *file = codefile_read(path, &len, err, errn);
	if (!file)
		return NULL;
	CodeFile *cf = codefile_load_mem(file, len, err, errn);
	free(file);
	return cf;
}

CodeFile *codefile_load_mem(const uint8_t *file, uint32_t len, char *err, int errn)
{
	if (len < sizeof(Ehdr)) {
		set_err(err, errn, "not an ARM code file");
		return NULL;
	}
	const Ehdr *eh = (const Ehdr *)file;
	if (memcmp(eh->ident, "\x7f" "ELF\x01\x01", 6) != 0 || eh->type != 3 || eh->machine != 40 ||
	    eh->phoff + (uint32_t)eh->phnum * sizeof(Phdr) > len) {
		set_err(err, errn, "not an ARM code file");
		return NULL;
	}
	const Phdr *ph = (const Phdr *)(file + eh->phoff);
	/* Once the VM domain is closed the whole block is read-only: writing to it crashed
	 * the console. Only data the loader itself fills in (relocated pointers, the
	 * GNU_RELRO range) may sit in writable segments; the code keeps its state in memory
	 * the runtime hands it. */
	uint32_t relro_lo = 0, relro_hi = 0;
	for (int i = 0; i < eh->phnum; i++)
		if (ph[i].type == PT_GNU_RELRO_) {
			relro_lo = ph[i].vaddr;
			relro_hi = ph[i].vaddr + ph[i].memsz;
		}
	for (int i = 0; i < eh->phnum; i++) {
		if (ph[i].type != PT_LOAD_ || !(ph[i].flags & 2) || ph[i].memsz == 0)
			continue;
		if (ph[i].vaddr < relro_lo || ph[i].vaddr + ph[i].memsz > relro_hi) {
			snprintf(err, errn, "the code file has %u bytes of writable data at 0x%x (not allowed)",
			         (unsigned)ph[i].memsz, (unsigned)ph[i].vaddr);
			return NULL;
		}
	}
	uint32_t top = 0;
	for (int i = 0; i < eh->phnum; i++) {
		if (ph[i].type != PT_LOAD_)
			continue;
		if (ph[i].offset + ph[i].filesz > len || ph[i].filesz > ph[i].memsz) {
			set_err(err, errn, "damaged code file");
			return NULL;
		}
		if (ph[i].vaddr + ph[i].memsz > top)
			top = ph[i].vaddr + ph[i].memsz;
	}

	CodeFile *cf = calloc(1, sizeof(*cf));
	cf->size = (top + 0xfffff) & ~0xfffffu;   /* VM blocks come in whole megabytes */
	cf->block = sceKernelAllocMemBlockForVM("pt_code", cf->size);
	if (cf->block < 0) {
		snprintf(err, errn, "sceKernelAllocMemBlockForVM(%u KB) failed: 0x%08x",
		         (unsigned)(cf->size / 1024), (unsigned)cf->block);
		free(cf);
		return NULL;
	}
	void *base = NULL;
	sceKernelGetMemBlockBase(cf->block, &base);
	cf->base = base;

	sceKernelOpenVMDomain();
	memset(cf->base, 0, cf->size);
	const Phdr *dyn = NULL;
	for (int i = 0; i < eh->phnum; i++) {
		if (ph[i].type == PT_LOAD_)
			memcpy(cf->base + ph[i].vaddr, file + ph[i].offset, ph[i].filesz);
		else if (ph[i].type == PT_DYNAMIC_)
			dyn = &ph[i];
	}
	bool ok = dyn != NULL;
	if (!ok)
		set_err(err, errn, "no dynamic section");
	uint32_t rel = 0, relsz = 0, jmprel = 0, pltrelsz = 0, hash = 0, symtab = 0, strtab = 0;
	if (ok) {
		for (const uint32_t *d = (const uint32_t *)(cf->base + dyn->vaddr); d[0] != DT_NULL_; d += 2) {
			switch (d[0]) {
			case DT_REL_: rel = d[1]; break;
			case DT_RELSZ_: relsz = d[1]; break;
			case DT_JMPREL_: jmprel = d[1]; break;
			case DT_PLTRELSZ_: pltrelsz = d[1]; break;
			case DT_HASH_: hash = d[1]; break;
			case DT_SYMTAB_: symtab = d[1]; break;
			case DT_STRTAB_: strtab = d[1]; break;
			}
		}
		if (!hash || !symtab || !strtab) {
			ok = false;
			set_err(err, errn, "no symbol table (link with --hash-style=sysv)");
		}
	}
	if (ok) {
		cf->syms = (const Sym *)(cf->base + symtab);
		cf->strs = (const char *)(cf->base + strtab);
		cf->nsyms = ((const uint32_t *)(cf->base + hash))[1];   /* nchain */
		ok = apply_rel(cf, rel, relsz, err, errn) && apply_rel(cf, jmprel, pltrelsz, err, errn);
	}
	sceKernelCloseVMDomain();
	sceKernelSyncVMDomain(cf->block, cf->base, cf->size);
	if (!ok) {
		sceKernelFreeMemBlock(cf->block);
		free(cf);
		return NULL;
	}
	return cf;
}

void *codefile_sym(CodeFile *cf, const char *name)
{
	if (!cf)
		return NULL;
	for (uint32_t i = 1; i < cf->nsyms; i++)
		if (cf->syms[i].shndx != 0 && strcmp(cf->strs + cf->syms[i].name, name) == 0)
			return cf->base + cf->syms[i].value;
	return NULL;
}

void codefile_free(CodeFile *cf)
{
	if (cf) {
		sceKernelFreeMemBlock(cf->block);
		free(cf);
	}
}

void codefile_info(CodeFile *cf, void **base, unsigned *size)
{
	*base = cf ? cf->base : NULL;
	*size = cf ? cf->size : 0;
}

#elif defined(_WIN32)
/* PC: the same generated code, compiled into a DLL */
#include <windows.h>

struct CodeFile { HMODULE h; };

CodeFile *codefile_load(const char *path, char *err, int errn)
{
	HMODULE h = LoadLibraryA(path);
	if (!h) {
		snprintf(err, errn, "LoadLibrary failed (%lu)", (unsigned long)GetLastError());
		return NULL;
	}
	CodeFile *cf = calloc(1, sizeof(*cf));
	cf->h = h;
	return cf;
}

void *codefile_sym(CodeFile *cf, const char *name)
{
	return cf ? (void *)GetProcAddress(cf->h, name) : NULL;
}

void codefile_free(CodeFile *cf)
{
	if (cf) {
		FreeLibrary(cf->h);
		free(cf);
	}
}

void codefile_info(CodeFile *cf, void **base, unsigned *size)
{
	*base = cf ? (void *)cf->h : NULL;
	*size = 0;
}

#else
struct CodeFile { int unused; };
CodeFile *codefile_load(const char *path, char *err, int errn)
{
	(void)path;
	snprintf(err, errn, "code files are not supported on this platform");
	return NULL;
}
void *codefile_sym(CodeFile *cf, const char *name) { (void)cf; (void)name; return NULL; }
void codefile_free(CodeFile *cf) { (void)cf; }
void codefile_info(CodeFile *cf, void **base, unsigned *size) { (void)cf; *base = NULL; *size = 0; }
#endif
