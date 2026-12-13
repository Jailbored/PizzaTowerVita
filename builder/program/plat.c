/* The builder program's system layer: see plat.h. */
#ifndef _WIN32
#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#endif
#include "plat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WORK_NAME "PizzaTowerBuilder-work"
static char work[4096];
static void (*on_close)(void);

#ifdef _WIN32
/* ------------------------------------------------------------------------------ Windows */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <io.h>
#include <shellapi.h>
#include <shobjidl.h>

static HANDLE job, lock_file = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION cs;

static wchar_t *wide(const char *s)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
	wchar_t *w = malloc((size_t)n * sizeof *w);
	MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
	return w;
}
static bool narrow(const wchar_t *w, char *out, size_t n)
{
	return WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n, NULL, NULL) > 0;
}

static BOOL WINAPI ctrl(DWORD type)
{
	(void)type;
	if (on_close)
		on_close();
	ExitProcess(0);
	return TRUE;
}

void plat_start(int *argc, char ***argv, void (*closing)(void))
{
	on_close = closing;
	InitializeCriticalSection(&cs);
	SetConsoleOutputCP(CP_UTF8);
	SetConsoleTitleW(L"Pizza Tower Vita Builder");
	SetConsoleCtrlHandler(ctrl, TRUE);
	/* a click into the window would otherwise hold the program up until a key is pressed */
	HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
	DWORD mode;
	if (GetConsoleMode(in, &mode))
		SetConsoleMode(in, (mode & ~(DWORD)ENABLE_QUICK_EDIT_MODE) | ENABLE_EXTENDED_FLAGS);
	int n;
	wchar_t **w = CommandLineToArgvW(GetCommandLineW(), &n);
	if (w) {
		*argc = n;
		*argv = calloc((size_t)n + 1, sizeof **argv);
		for (int i = 0; i < n; i++) {
			(*argv)[i] = calloc(4096, 1);
			narrow(w[i], (*argv)[i], 4096);
		}
	}
	/* the compilers belong to this job, so none is left running if the program is stopped */
	job = CreateJobObjectW(NULL, NULL);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
	memset(&li, 0, sizeof li);
	li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
}

bool plat_program_dir(char *out, size_t n)
{
	wchar_t w[4096];
	DWORD k = GetModuleFileNameW(NULL, w, 4096);
	if (!k || k >= 4096)
		return false;
	wchar_t *s = wcsrchr(w, L'\\');
	if (s)
		*s = 0;
	return narrow(w, out, n);
}

FILE *plat_fopen(const char *path, const char *mode)
{
	wchar_t *w = wide(path), *m = wide(mode);
	FILE *f = _wfopen(w, m);
	free(w);
	free(m);
	return f;
}
bool plat_flush(FILE *f) { return fflush(f) == 0 && _commit(_fileno(f)) == 0; }
double plat_size(const char *path)
{
	wchar_t *w = wide(path);
	WIN32_FILE_ATTRIBUTE_DATA a;
	bool ok = GetFileAttributesExW(w, GetFileExInfoStandard, &a) && !(a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
	free(w);
	return ok ? a.nFileSizeHigh * 4294967296.0 + a.nFileSizeLow : -1;
}
bool plat_is_dir(const char *path)
{
	wchar_t *w = wide(path);
	DWORD a = GetFileAttributesW(w);
	free(w);
	return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
bool plat_mkdir(const char *path)
{
	wchar_t *w = wide(path);
	bool ok = CreateDirectoryW(w, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
	free(w);
	return ok;
}
void plat_delete(const char *path)
{
	wchar_t *w = wide(path);
	DeleteFileW(w);
	free(w);
}
void plat_list(const char *dir, void (*fn)(void *user, const char *name, bool is_dir), void *user)
{
	char p[4200], name[1024];
	snprintf(p, sizeof p, "%s/*", dir);
	wchar_t *w = wide(p);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(w, &fd);
	free(w);
	if (h == INVALID_HANDLE_VALUE)
		return;
	do {
		if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0 && narrow(fd.cFileName, name, sizeof name))
			fn(user, name, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
}

int plat_pick_folder(const char *title, char *out, size_t n)
{
	static bool started;
	if (!started) {
		CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
		started = true;
	}
	IFileOpenDialog *d;
	if (FAILED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&d)))
		return -1;
	DWORD o = 0;
	IFileOpenDialog_GetOptions(d, &o);
	IFileOpenDialog_SetOptions(d, o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
	wchar_t *t = wide(title);
	IFileOpenDialog_SetTitle(d, t);
	free(t);
	int r = 0;
	HRESULT hr = IFileOpenDialog_Show(d, GetConsoleWindow());
	if (SUCCEEDED(hr)) {
		IShellItem *it;
		PWSTR path;
		r = -1;
		if (SUCCEEDED(IFileOpenDialog_GetResult(d, &it))) {
			if (SUCCEEDED(IShellItem_GetDisplayName(it, SIGDN_FILESYSPATH, &path))) {
				r = narrow(path, out, n) ? 1 : -1;
				CoTaskMemFree(path);
			}
			IShellItem_Release(it);
		}
	} else if (hr != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
		r = -1;
	}
	IFileOpenDialog_Release(d);
	return r;
}

bool plat_steam_dir(int i, char *out, size_t n)
{
	wchar_t w[2048];
	DWORD size = sizeof w;
	return i == 0 && RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, NULL, w, &size) == 0 &&
	       narrow(w, out, n);
}

bool plat_read_line(char *out, size_t n)
{
	HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
	DWORD mode, got = 0;
	if (!GetConsoleMode(in, &mode))
		return fgets(out, (int)n, stdin) != NULL;
	wchar_t w[2048];
	if (!ReadConsoleW(in, w, 2047, &got, NULL) || !got)
		return false;
	w[got] = 0;
	return narrow(w, out, n);
}
void plat_busy(bool on) { SetThreadExecutionState(ES_CONTINUOUS | (on ? ES_SYSTEM_REQUIRED : 0)); }
bool plat_exists(const char *path)
{
	wchar_t *w = wide(path);
	bool yes = GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES;
	free(w);
	return yes;
}

/* deletes what is in the folder dir (never follows a link out of it) */
static bool clear(const wchar_t *dir)   /* true: all of it is deleted, except the lock file */
{
	wchar_t p[4096];
	WIN32_FIND_DATAW fd;
	bool all = true;
	swprintf(p, 4096, L"%ls\\*", dir);
	HANDLE h = FindFirstFileW(p, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return true;
	do {
		if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0 || wcscmp(fd.cFileName, L"in-use") == 0)
			continue;
		if (swprintf(p, 4096, L"%ls\\%ls", dir, fd.cFileName) < 0) {
			all = false;
			continue;
		}
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
			/* never through a link to another folder */
			bool link = fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT;
			all = (link || clear(p)) && RemoveDirectoryW(p) && all;
		} else {
			all = DeleteFileW(p) && all;
		}
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return all;
}

/* deletes a work folder that we hold the lock of. What is still in use is tried again for a
 * moment; if something stays, so does the lock file, and the next start deletes the rest. */
static void remove_work(const wchar_t *dir, HANDLE lock)
{
	wchar_t p[4096];
	bool all = clear(dir);
	for (int i = 0; i < 40 && !all; i++) {
		Sleep(50);
		all = clear(dir);
	}
	CloseHandle(lock);
	swprintf(p, 4096, L"%ls\\in-use", dir);
	if (all && DeleteFileW(p))
		RemoveDirectoryW(dir);
}

/* the i-th work folder, if it is free: its lock, or INVALID_HANDLE_VALUE. make: also if it is not
 * there yet. A folder of that name without our file in it is not ours and is left alone. */
static HANDLE claim(const wchar_t *tmp, int i, wchar_t dir[4096], bool make)
{
	wchar_t p[4096];
	swprintf(dir, 4096, i == 1 ? L"%ls%hs" : L"%ls%hs%d", tmp, WORK_NAME, i);
	swprintf(p, 4096, L"%ls\\in-use", dir);
	bool made = make && CreateDirectoryW(dir, NULL);
	return CreateFileW(p, GENERIC_WRITE, 0, NULL, made ? CREATE_NEW : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}

bool plat_work_dir(char *out, size_t n)
{
	wchar_t tmp[2048], dir[4096];
	DWORD k = GetTempPathW(2048, tmp);
	if (!k || k >= 2048)
		return false;
	/* a second copy of the program gets the next name */
	int mine = 0;
	for (int i = 1; i <= 8 && !mine; i++) {
		lock_file = claim(tmp, i, dir, true);
		if (lock_file != INVALID_HANDLE_VALUE)
			mine = i;
	}
	if (!mine || !narrow(dir, work, sizeof work) || !narrow(dir, out, n) || !SetCurrentDirectoryW(dir))
		return false;
	clear(dir);
	for (int i = 1; i <= 8; i++) {   /* left by a copy that was stopped the hard way */
		HANDLE h = i == mine ? INVALID_HANDLE_VALUE : claim(tmp, i, dir, false);
		if (h == INVALID_HANDLE_VALUE)
			continue;
		remove_work(dir, h);
	}
	return true;
}

void plat_work_clear(void)
{
	if (!work[0])
		return;
	wchar_t *w = wide(work);
	clear(w);
	free(w);
}

void plat_work_leave(void)
{
	if (!work[0])
		return;
	wchar_t tmp[2048];
	wchar_t *w = wide(work);
	GetTempPathW(2048, tmp);
	SetCurrentDirectoryW(tmp);
	remove_work(w, lock_file);
	lock_file = INVALID_HANDLE_VALUE;
	free(w);
	work[0] = 0;
}

double plat_disk_free(const char *dir)
{
	ULARGE_INTEGER a;
	wchar_t *w = wide(dir);
	bool ok = GetDiskFreeSpaceExW(w, &a, NULL, NULL);
	free(w);
	return ok ? (double)a.QuadPart : 1e18;
}
int plat_cpus(void)
{
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	return (int)si.dwNumberOfProcessors;
}
double plat_ram_gb(void)
{
	MEMORYSTATUSEX m = { sizeof m };
	return GlobalMemoryStatusEx(&m) ? m.ullAvailPhys / 1e9 : 4;
}
void plat_setenv(const char *name, const char *value)
{
	wchar_t *a = wide(name), *b = wide(value);
	SetEnvironmentVariableW(a, b);
	free(a);
	free(b);
}
void plat_sleep(int ms) { Sleep((DWORD)ms); }
double plat_seconds(void) { return GetTickCount64() / 1000.0; }

/* one argument quoted the way Windows programs split their command line again */
static void quote(char *out, size_t n, const char *a)
{
	size_t o = strlen(out);
	#define PUT(c) do { if (o + 1 < n) out[o++] = (c); } while (0)
	if (o)
		PUT(' ');
	bool q = !*a || strpbrk(a, " \t\"");
	if (q)
		PUT('"');
	int slashes = 0;
	for (; *a; a++) {
		if (*a == '\\') {
			slashes++;
			PUT('\\');
			continue;
		}
		if (*a == '"')
			for (int i = 0; i <= slashes; i++)
				PUT('\\');
		slashes = 0;
		PUT(*a);
	}
	if (q) {
		for (int i = 0; i < slashes; i++)
			PUT('\\');
		PUT('"');
	}
	#undef PUT
	out[o] = 0;
}

int plat_run(char *const *argv, const char *log)
{
	size_t n = 16;
	for (int i = 0; argv[i]; i++)
		n += 2 * strlen(argv[i]) + 4;
	char *line = calloc(n, 1);
	for (int i = 0; argv[i]; i++)
		quote(line, n, argv[i]);
	wchar_t *wl = wide(line), *exe = wide(argv[0]), *wlog = wide(log);
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
	HANDLE out = CreateFileW(wlog, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, NULL);
	HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
	STARTUPINFOEXW si;
	PROCESS_INFORMATION pi;
	memset(&si, 0, sizeof si);
	si.StartupInfo.cb = sizeof si;
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdInput = nul;
	si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = out;
	/* only these two handles are passed on, not those of the other compilers starting now */
	SIZE_T an = 0;
	InitializeProcThreadAttributeList(NULL, 1, 0, &an);
	si.lpAttributeList = malloc(an);
	HANDLE pass[2] = { nul, out };
	InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &an);
	UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, pass, sizeof pass, NULL, NULL);
	DWORD code = (DWORD)-1;
	if (CreateProcessW(exe, wl, NULL, NULL, TRUE,
	                   CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS | EXTENDED_STARTUPINFO_PRESENT,
	                   NULL, NULL, &si.StartupInfo, &pi)) {
		AssignProcessToJobObject(job, pi.hProcess);
		ResumeThread(pi.hThread);
		WaitForSingleObject(pi.hProcess, INFINITE);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
	DeleteProcThreadAttributeList(si.lpAttributeList);
	free(si.lpAttributeList);
	CloseHandle(out);
	CloseHandle(nul);
	free(line);
	free(wl);
	free(exe);
	free(wlog);
	return (int)code;
}
void plat_kill_all(void)
{
	TerminateJobObject(job, 1);
	Sleep(300);   /* until their files are closed */
}

struct PlatThread { HANDLE h; PlatFn fn; void *arg; };
static DWORD WINAPI thread_main(LPVOID p)
{
	PlatThread *t = p;
	t->fn(t->arg);
	return 0;
}
PlatThread *plat_thread(PlatFn fn, void *arg)
{
	PlatThread *t = calloc(1, sizeof *t);
	t->fn = fn;
	t->arg = arg;
	t->h = CreateThread(NULL, 0, thread_main, t, 0, NULL);
	return t;
}
void plat_join(PlatThread *t)
{
	WaitForSingleObject(t->h, INFINITE);
	CloseHandle(t->h);
	free(t);
}
void plat_lock(void) { EnterCriticalSection(&cs); }
void plat_unlock(void) { LeaveCriticalSection(&cs); }

#else
/* ------------------------------------------------------------------------ Linux and macOS */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/sysctl.h>
#endif

static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
static int lock_fd = -1;
#define MAX_KIDS 256
static pid_t kids[MAX_KIDS];
static bool no_more_kids;      /* the program ends */
static pthread_mutex_t kid_mx = PTHREAD_MUTEX_INITIALIZER;

static void *wait_close(void *p)
{
	int sig;
	sigwait(p, &sig);
	if (on_close)
		on_close();
	_exit(0);
	return NULL;
}

void plat_start(int *argc, char ***argv, void (*closing)(void))
{
	(void)argc;
	(void)argv;
	on_close = closing;
	/* one thread waits for these, so closing() may do anything */
	static sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGHUP);
	pthread_sigmask(SIG_BLOCK, &set, NULL);
	pthread_t t;
	pthread_create(&t, NULL, wait_close, &set);
	pthread_detach(t);
}

bool plat_program_dir(char *out, size_t n)
{
	char p[4096], r[PATH_MAX];
#ifdef __APPLE__
	uint32_t k = sizeof p;
	if (_NSGetExecutablePath(p, &k) != 0)
		return false;
#else
	ssize_t k = readlink("/proc/self/exe", p, sizeof p - 1);
	if (k <= 0)
		return false;
	p[k] = 0;
#endif
	if (!realpath(p, r))
		return false;
	char *s = strrchr(r, '/');
	if (s)
		*s = 0;
	return snprintf(out, n, "%s", r) < (int)n;
}
FILE *plat_fopen(const char *path, const char *mode) { return fopen(path, mode); }
bool plat_flush(FILE *f) { return fflush(f) == 0 && fsync(fileno(f)) == 0; }
double plat_size(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode) ? (double)st.st_size : -1;
}
bool plat_is_dir(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}
bool plat_mkdir(const char *path) { return mkdir(path, 0777) == 0 || (errno == EEXIST && plat_is_dir(path)); }
void plat_delete(const char *path) { unlink(path); }
void plat_list(const char *dir, void (*fn)(void *user, const char *name, bool is_dir), void *user)
{
	DIR *d = opendir(dir);
	struct dirent *e;
	char p[4200];
	while (d && (e = readdir(d)))
		if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0 &&
		    snprintf(p, sizeof p, "%s/%s", dir, e->d_name) < (int)sizeof p)
			fn(user, e->d_name, plat_is_dir(p));
	if (d)
		closedir(d);
}

/* runs one of the system's folder pickers; title has no characters special to the shell */
static int ask(const char *cmd, char *out, size_t n)
{
	FILE *f = popen(cmd, "r");
	if (!f)
		return -1;
	out[0] = 0;
	char *got = fgets(out, (int)n, f);
	int st = pclose(f);
	out[strcspn(out, "\r\n")] = 0;
	return got && out[0] ? 1 : WIFEXITED(st) && WEXITSTATUS(st) == 1 ? 0 : -1;   /* 1: cancelled */
}
int plat_pick_folder(const char *title, char *out, size_t n)
{
	char cmd[512];
#ifdef __APPLE__
	snprintf(cmd, sizeof cmd, "osascript -e 'POSIX path of (choose folder with prompt \"%s\")' 2>/dev/null", title);
	return ask(cmd, out, n);
#else
	if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY"))
		return -1;
	snprintf(cmd, sizeof cmd, "zenity --file-selection --directory --title='%s' 2>/dev/null", title);
	int r = ask(cmd, out, n);
	if (r < 0) {
		snprintf(cmd, sizeof cmd, "kdialog --title '%s' --getexistingdirectory \"$HOME\" 2>/dev/null", title);
		r = ask(cmd, out, n);
	}
	return r;
#endif
}

bool plat_steam_dir(int i, char *out, size_t n)
{
	static const char *const at[] = {
#ifdef __APPLE__
		"Library/Application Support/Steam",
#else
		".local/share/Steam", ".steam/steam", ".var/app/com.valvesoftware.Steam/.local/share/Steam",
		"snap/steam/common/.local/share/Steam",
#endif
	};
	const char *home = getenv("HOME");
	return home && i < (int)(sizeof at / sizeof *at) && snprintf(out, n, "%s/%s", home, at[i]) < (int)n;
}
bool plat_read_line(char *out, size_t n) { return fgets(out, (int)n, stdin) != NULL; }
void plat_busy(bool on) { (void)on; }
bool plat_exists(const char *path) { return access(path, F_OK) == 0; }

/* deletes what is in the folder dir (never follows a link out of it) */
static void clear(const char *dir)
{
	DIR *d = opendir(dir);
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		char p[4096];
		struct stat st;
		if (snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p || lstat(p, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode)) {
			clear(p);
			rmdir(p);
		} else if (strcmp(e->d_name, "in-use") != 0) {
			unlink(p);
		}
	}
	closedir(d);
}

/* the i-th work folder, if it is free: its lock, or -1. make: also if it is not there yet.
 * A folder of that name without our file in it, or another user's, is left alone. */
static int claim(const char *tmp, int i, char dir[2048], bool make)
{
	char p[2100];
	struct stat st;
	if (i == 1)
		snprintf(dir, 2048, "%s/%s", tmp, WORK_NAME);
	else
		snprintf(dir, 2048, "%s/%s%d", tmp, WORK_NAME, i);
	bool made = make && mkdir(dir, 0700) == 0;
	if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid())
		return -1;
	snprintf(p, sizeof p, "%s/in-use", dir);
	int fd = open(p, O_RDWR | O_NOFOLLOW | O_CLOEXEC | (made ? O_CREAT : 0), 0600);
	if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) {
		close(fd);
		fd = -1;
	}
	if (fd < 0 && made)
		rmdir(dir);
	return fd;
}

bool plat_work_dir(char *out, size_t n)
{
	const char *tmp = getenv("TMPDIR");
	char dir[2048], p[PATH_MAX];
	if (!tmp || !*tmp)
		tmp = "/tmp";
	/* a second copy of the program gets the next name */
	int mine = 0;
	for (int i = 1; i <= 8 && !mine; i++)
		if ((lock_fd = claim(tmp, i, dir, true)) >= 0)
			mine = i;
	if (!mine || !realpath(dir, p) || chdir(p) != 0 || snprintf(work, sizeof work, "%s", p) >= (int)sizeof work)
		return false;
	clear(work);
	for (int i = 1; i <= 8; i++) {   /* left by a copy that was stopped the hard way */
		int fd = i == mine ? -1 : claim(tmp, i, dir, false);
		if (fd < 0)
			continue;
		clear(dir);
		snprintf(p, sizeof p, "%s/in-use", dir);
		unlink(p);
		rmdir(dir);
		close(fd);
	}
	return snprintf(out, n, "%s", work) < (int)n;
}

void plat_work_clear(void)
{
	if (work[0])
		clear(work);
}
void plat_work_leave(void)
{
	if (!work[0])
		return;
	char p[4200];
	clear(work);
	snprintf(p, sizeof p, "%s/in-use", work);
	unlink(p);
	if (chdir("/") == 0)
		rmdir(work);
	work[0] = 0;
}

double plat_disk_free(const char *dir)
{
	struct statvfs v;
	return statvfs(dir, &v) == 0 ? (double)v.f_bavail * v.f_frsize : 1e18;
}
int plat_cpus(void)
{
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	return n > 0 ? (int)n : 2;
}
double plat_ram_gb(void)
{
#ifdef __APPLE__
	/* macOS keeps memory full on purpose: count most of what is built in */
	uint64_t m = 0;
	size_t n = sizeof m;
	return sysctlbyname("hw.memsize", &m, &n, NULL, 0) == 0 ? m * 0.6 / 1e9 : 4;
#else
	FILE *f = fopen("/proc/meminfo", "r");
	char line[256];
	double kb = 4e6;
	while (f && fgets(line, sizeof line, f))
		if (sscanf(line, "MemAvailable: %lf", &kb) == 1)
			break;
	if (f)
		fclose(f);
	return kb / 1e6;
#endif
}
void plat_setenv(const char *name, const char *value) { setenv(name, value, 1); }
void plat_sleep(int ms) { usleep((useconds_t)ms * 1000); }
double plat_seconds(void)
{
	struct timeval t;
	gettimeofday(&t, NULL);
	return t.tv_sec + t.tv_usec / 1e6;
}
int plat_run(char *const *argv, const char *log)
{
	int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	int nul = open("/dev/null", O_RDONLY | O_CLOEXEC);
	pthread_mutex_lock(&kid_mx);
	int slot = 0;
	while (slot < MAX_KIDS && kids[slot])
		slot++;
	pid_t pid = slot < MAX_KIDS && !no_more_kids ? fork() : -1;
	if (pid == 0) {
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		dup2(nul, 0);
		dup2(fd, 1);
		dup2(fd, 2);
		setpgid(0, 0);   /* a group of its own: plat_kill_all stops the programs it starts as well */
		setpriority(PRIO_PROCESS, 0, 10);
		execv(argv[0], argv);
		_exit(127);
	}
	if (pid > 0) {
		setpgid(pid, pid);
		kids[slot] = pid;
	}
	pthread_mutex_unlock(&kid_mx);
	if (fd >= 0)
		close(fd);
	if (nul >= 0)
		close(nul);
	if (pid < 0)
		return -1;
	int st = 0;
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	pthread_mutex_lock(&kid_mx);
	kids[slot] = 0;
	pthread_mutex_unlock(&kid_mx);
	return WIFEXITED(st) && WEXITSTATUS(st) != 127 ? WEXITSTATUS(st) : -1;
}
void plat_kill_all(void)
{
	pthread_mutex_lock(&kid_mx);
	for (int i = 0; i < MAX_KIDS; i++)
		if (kids[i])
			kill(-kids[i], SIGKILL);
	no_more_kids = true;
	pthread_mutex_unlock(&kid_mx);
	usleep(200000);
}

struct PlatThread { pthread_t t; PlatFn fn; void *arg; };
static void *thread_main(void *p)
{
	PlatThread *t = p;
	t->fn(t->arg);
	return NULL;
}
PlatThread *plat_thread(PlatFn fn, void *arg)
{
	PlatThread *t = calloc(1, sizeof *t);
	t->fn = fn;
	t->arg = arg;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setstacksize(&a, 8 << 20);   /* macOS gives threads only 512 KB */
	pthread_create(&t->t, &a, thread_main, t);
	pthread_attr_destroy(&a);
	return t;
}
void plat_join(PlatThread *t)
{
	pthread_join(t->t, NULL);
	free(t);
}
void plat_lock(void) { pthread_mutex_lock(&mx); }
void plat_unlock(void) { pthread_mutex_unlock(&mx); }
#endif

/* ------------------------------------------------------------------------------ shared */

char *plat_read(const char *path, size_t *len)
{
	FILE *f = plat_fopen(path, "rb");
	if (!f)
		return NULL;
	size_t cap = 1 << 16, n = 0, k;
	char *p = malloc(cap + 1);
	while (p && (k = fread(p + n, 1, cap - n, f)) > 0) {
		n += k;
		if (n == cap)
			p = realloc(p, (cap *= 2) + 1);
	}
	fclose(f);
	if (p)
		p[n] = 0;
	if (len)
		*len = n;
	return p;
}
