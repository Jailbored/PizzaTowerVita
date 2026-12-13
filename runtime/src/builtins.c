/* Built-in function table: lookup by name at load time, dispatch by index. */
#include "builtins.h"
#include "prof.h"

static const Builtin **table;
static int ntable;

static void build_table(void)
{
	if (table)
		return;
	const Builtin *lists[] = { core_builtins, draw_builtins, particle_builtins, game_builtins };
	int n = 0;
	for (size_t l = 0; l < sizeof(lists) / sizeof(lists[0]); l++)
		for (const Builtin *b = lists[l]; b->name; b++)
			n++;
	table = malloc(n * sizeof(Builtin *));
	for (size_t l = 0; l < sizeof(lists) / sizeof(lists[0]); l++)
		for (const Builtin *b = lists[l]; b->name; b++) {
			for (int i = 0; i < ntable; i++)
				if (strcmp(table[i]->name, b->name) == 0)
					fprintf(stderr, "[builtins] %s is registered twice\n", b->name);
			table[ntable++] = b;
		}
}

int builtin_lookup(const char *name)
{
	build_table();
	for (int i = 0; i < ntable; i++)
		if (strcmp(table[i]->name, name) == 0)
			return i;
	return -1;
}

const Builtin *builtin_get(int index)
{
	if (!table)
		build_table();
	return (index >= 0 && index < ntable) ? table[index] : NULL;
}

/* PT_LOG_BUILTIN is set: every builtin call must go through builtin_call (vm.c calls the
 * builtins' functions directly otherwise) */
bool builtin_logging(void)
{
	static int v = -1;
	if (v < 0)
		v = getenv("PT_LOG_BUILTIN") != NULL;
	return v;
}

void builtin_call(VM *vm, int index, RValue *ret, int argc, RValue *args)
{
	const Builtin *b = builtin_get(index);
	if (!b) {
		*ret = rv_undef();
		return;
	}
	if (g_prof_on) {
		prof_enter(PROF_BUILTIN + index);
		b->fn(vm, ret, argc, args);
		prof_leave();
	} else {
		b->fn(vm, ret, argc, args);
	}

	/* PT_LOG_BUILTIN=name logs every call of that builtin with its result.
	 * A trailing * matches a prefix ("draw_*"); PT_LOG_FRAME=N limits the log
	 * to one frame and adds the calling code entry. */
	static const char *log_name;
	static size_t log_len;
	static bool log_prefix, log_init;
	static long long log_frame = -1;
	if (!log_init) {
		log_name = getenv("PT_LOG_BUILTIN");
		if (log_name) {
			log_len = strlen(log_name);
			log_prefix = log_len && log_name[log_len - 1] == '*';
			if (log_prefix)
				log_len--;
		}
		const char *f = getenv("PT_LOG_FRAME");
		if (f)
			log_frame = atoll(f);
		log_init = true;
	}
	if (log_name && (log_prefix ? strncmp(log_name, b->name, log_len) == 0 : strcmp(log_name, b->name) == 0) &&
	    (log_frame < 0 || (long long)vm->frame == log_frame)) {
		if (log_frame >= 0) {
			int c = vm_current_code();
			fprintf(stderr, "[%s] ", c >= 0 ? vm->data->code[c].name : "?");
		}
		fprintf(stderr, "[call] %s(", b->name);
		for (int i = 0; i < argc; i++) {
			GMString *s = rv_to_string(args[i]);
			fprintf(stderr, "%s%s:%s", i ? ", " : "", rv_kind_name(args[i]), s->text);
			rv_release(rv_strobj(s));
		}
		GMString *r = rv_to_string(*ret);
		fprintf(stderr, ") -> %s\n", r->text);
		rv_release(rv_strobj(r));
	}
}
