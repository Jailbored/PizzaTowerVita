/* GameMaker particle systems: the subset Pizza Tower uses (sprite particle
 * types with life, scale and speed; rectangular emitter regions; bursts).
 * Systems update once per step and draw at their depth in the draw list. */
#include "builtins.h"

void draw_sprite_ext_(int spr, double sub, double x, double y, double xs, double ys, double rot,
                      uint32_t col, double alpha);

typedef struct {
	bool used;
	int sprite;
	bool animate, stretch, random_img;
	double life_min, life_max;
	double xscale, yscale, size_min, size_max, size_incr;
	double speed_min, speed_max, speed_incr;
	double dir_min, dir_max, dir_incr;
	double ang_min, ang_max, ang_incr;
	bool ang_relative;
	double grav, grav_dir;
	uint32_t color;
	double alpha;
} PartType;

typedef struct {
	int type;
	double x, y, speed, dir, ang, size;
	double age, life;
	double img;
} Particle;

typedef struct {
	bool used;
	double xmin, xmax, ymin, ymax;
	int shape, distr;
} Emitter;

typedef struct {
	bool used;
	double depth;
	bool auto_update, auto_draw;
	Particle *parts;
	int nparts, cap;
	Emitter *em;
	int nem;
} PartSystem;

static PartType *types;
static int ntypes;
static PartSystem *systems;
static int nsystems;

static double rnd(double a, double b) { return a + (b - a) * rng_real(); }

static PartType *type_at(int64_t i) { return i >= 0 && i < ntypes && types[i].used ? &types[i] : NULL; }
static PartSystem *sys_at(int64_t i) { return i >= 0 && i < nsystems && systems[i].used ? &systems[i] : NULL; }
static Emitter *em_at(PartSystem *ps, int64_t i) { return ps && i >= 0 && i < ps->nem && ps->em[i].used ? &ps->em[i] : NULL; }

/* ------------------------------------------------------------- types */

BI(part_type_create)
{
	UNUSED;
	int i = 0;
	while (i < ntypes && types[i].used)
		i++;
	if (i == ntypes)
		types = realloc(types, ++ntypes * sizeof(PartType));
	types[i] = (PartType){ .used = true, .sprite = -1, .life_min = 100, .life_max = 100,
	                       .xscale = 1, .yscale = 1, .size_min = 1, .size_max = 1,
	                       .color = 0xffffff, .alpha = 1, .grav_dir = 270 };
	*ret = rv_real(i);
}
BI(part_type_destroy) { UNUSED; PartType *t = type_at(I(0)); if (t) t->used = false; *ret = rv_undef(); }
BI(part_type_sprite)
{
	UNUSED;
	PartType *t = type_at(I(0));
	if (t) {
		t->sprite = (int)I(1);
		t->animate = B(2);
		t->stretch = B(3);
		t->random_img = B(4);
	}
	*ret = rv_undef();
}
BI(part_type_life)
{
	UNUSED;
	PartType *t = type_at(I(0));
	if (t) {
		t->life_min = R(1);
		t->life_max = R(2);
	}
	*ret = rv_undef();
}
BI(part_type_scale)
{
	UNUSED;
	PartType *t = type_at(I(0));
	if (t) {
		t->xscale = R(1);
		t->yscale = R(2);
	}
	*ret = rv_undef();
}
BI(part_type_size)
{
	UNUSED;
	PartType *t = type_at(I(0));
	if (t) {
		t->size_min = R(1);
		t->size_max = R(2);
		t->size_incr = R(3);
	}
	*ret = rv_undef();
}
BI(part_type_speed)
{
	UNUSED;
	PartType *t = type_at(I(0));
	if (t) {
		t->speed_min = R(1);
		t->speed_max = R(2);
		t->speed_incr = R(3);
	}
	*ret = rv_undef();
}
BI(part_type_direction)
{
	UNUSED;
	PartType *t = type_at(I(0));
	if (t) {
		t->dir_min = R(1);
		t->dir_max = R(2);
		t->dir_incr = R(3);
	}
	*ret = rv_undef();
}
BI(part_type_orientation)
{
	UNUSED;
	PartType *t = type_at(I(0));
	if (t) {
		t->ang_min = R(1);
		t->ang_max = R(2);
		t->ang_incr = R(3);
		t->ang_relative = B(5);
	}
	*ret = rv_undef();
}
BI(part_type_gravity)
{
	UNUSED;
	PartType *t = type_at(I(0));
	if (t) {
		t->grav = R(1);
		t->grav_dir = R(2);
	}
	*ret = rv_undef();
}
BI(part_type_alpha1) { UNUSED; PartType *t = type_at(I(0)); if (t) t->alpha = R(1); *ret = rv_undef(); }
BI(part_type_colour1) { UNUSED; PartType *t = type_at(I(0)); if (t) t->color = (uint32_t)I(1); *ret = rv_undef(); }

/* ----------------------------------------------------------- systems */

BI(part_system_create)
{
	UNUSED;
	int i = 0;
	while (i < nsystems && systems[i].used)
		i++;
	if (i == nsystems)
		systems = realloc(systems, ++nsystems * sizeof(PartSystem));
	systems[i] = (PartSystem){ .used = true, .auto_update = true, .auto_draw = true };
	*ret = rv_real(i);
}
BI(part_system_destroy)
{
	UNUSED;
	PartSystem *ps = sys_at(I(0));
	if (ps) {
		free(ps->parts);
		free(ps->em);
		*ps = (PartSystem){ 0 };
	}
	*ret = rv_undef();
}
BI(part_system_depth) { UNUSED; PartSystem *ps = sys_at(I(0)); if (ps) ps->depth = R(1); *ret = rv_undef(); }
BI(part_system_automatic_update) { UNUSED; PartSystem *ps = sys_at(I(0)); if (ps) ps->auto_update = B(1); *ret = rv_undef(); }
BI(part_system_automatic_draw) { UNUSED; PartSystem *ps = sys_at(I(0)); if (ps) ps->auto_draw = B(1); *ret = rv_undef(); }
BI(part_particles_clear) { UNUSED; PartSystem *ps = sys_at(I(0)); if (ps) ps->nparts = 0; *ret = rv_undef(); }
BI(part_particles_count) { UNUSED; PartSystem *ps = sys_at(I(0)); *ret = rv_real(ps ? ps->nparts : 0); }

static void spawn(PartSystem *ps, int type, double x, double y)
{
	PartType *t = type_at(type);
	if (!t)
		return;
	if (ps->nparts == ps->cap) {
		ps->cap = ps->cap ? ps->cap * 2 : 64;
		ps->parts = realloc(ps->parts, ps->cap * sizeof(Particle));
	}
	Particle *p = &ps->parts[ps->nparts++];
	p->type = type;
	p->x = x;
	p->y = y;
	p->life = floor(rnd(t->life_min, t->life_max) + 0.5);
	if (p->life < 1)
		p->life = 1;
	p->age = 0;
	p->speed = rnd(t->speed_min, t->speed_max);
	p->dir = rnd(t->dir_min, t->dir_max);
	p->ang = rnd(t->ang_min, t->ang_max);
	p->size = rnd(t->size_min, t->size_max);
	p->img = 0;
	if (t->random_img && t->sprite >= 0 && t->sprite < g_vm_for_log->data->nsprites)
		p->img = floor(rng_real() * g_vm_for_log->data->sprites[t->sprite].nframes);
}

/* ---------------------------------------------------------- emitters */

BI(part_emitter_create)
{
	UNUSED;
	PartSystem *ps = sys_at(I(0));
	*ret = rv_real(-1);
	if (!ps)
		return;
	int i = 0;
	while (i < ps->nem && ps->em[i].used)
		i++;
	if (i == ps->nem)
		ps->em = realloc(ps->em, ++ps->nem * sizeof(Emitter));
	ps->em[i] = (Emitter){ .used = true };
	*ret = rv_real(i);
}
BI(part_emitter_destroy) { UNUSED; Emitter *e = em_at(sys_at(I(0)), I(1)); if (e) e->used = false; *ret = rv_undef(); }
BI(part_emitter_region)
{
	UNUSED;
	Emitter *e = em_at(sys_at(I(0)), I(1));
	if (e) {
		e->xmin = R(2);
		e->xmax = R(3);
		e->ymin = R(4);
		e->ymax = R(5);
		e->shape = (int)I(6);
		e->distr = (int)I(7);
	}
	*ret = rv_undef();
}
BI(part_emitter_burst)
{
	UNUSED;
	PartSystem *ps = sys_at(I(0));
	Emitter *e = em_at(ps, I(1));
	*ret = rv_undef();
	if (!e)
		return;
	int n = (int)I(3);
	for (int k = 0; k < n; k++) {
		/* rectangle region, linear distribution (the only kinds the game uses) */
		spawn(ps, (int)I(2), rnd(e->xmin, e->xmax), rnd(e->ymin, e->ymax));
	}
}
BI(part_particles_create)
{
	UNUSED;
	PartSystem *ps = sys_at(I(0));
	*ret = rv_undef();
	if (ps)
		for (int k = 0; k < (int)I(4); k++)
			spawn(ps, (int)I(3), R(1), R(2));
}

/* ------------------------------------------------- per-frame update/draw */

void particles_step(void)
{
	for (int s = 0; s < nsystems; s++) {
		PartSystem *ps = &systems[s];
		if (!ps->used || !ps->auto_update)
			continue;
		int w = 0;
		for (int i = 0; i < ps->nparts; i++) {
			Particle p = ps->parts[i];
			PartType *t = type_at(p.type);
			if (!t || ++p.age >= p.life)
				continue;
			p.speed = fmax(0, p.speed + t->speed_incr);
			p.dir += t->dir_incr;
			p.ang += t->ang_incr;
			p.size = fmax(0, p.size + t->size_incr);
			double r = p.dir * M_PI / 180;
			double vx = p.speed * cos(r), vy = -p.speed * sin(r);
			if (t->grav != 0) {
				double gr = t->grav_dir * M_PI / 180;
				vx += t->grav * cos(gr);
				vy -= t->grav * sin(gr);
				p.speed = hypot(vx, vy);
				if (p.speed > 0)
					p.dir = atan2(-vy, vx) * 180 / M_PI;
			}
			p.x += vx;
			p.y += vy;
			ps->parts[w++] = p;
		}
		ps->nparts = w;
	}
}

int particles_systems(double *depths, int *ids, int max)
{
	int n = 0;
	for (int s = 0; s < nsystems && n < max; s++)
		if (systems[s].used && systems[s].auto_draw && systems[s].nparts > 0) {
			depths[n] = systems[s].depth;
			ids[n++] = s;
		}
	return n;
}

void particles_draw(int sys)
{
	PartSystem *ps = sys_at(sys);
	if (!ps)
		return;
	for (int i = 0; i < ps->nparts; i++) {
		Particle *p = &ps->parts[i];
		PartType *t = type_at(p->type);
		if (!t || t->sprite < 0 || t->sprite >= g_vm_for_log->data->nsprites)
			continue;
		int nf = g_vm_for_log->data->sprites[t->sprite].nframes;
		double img = p->img;
		if (t->stretch)
			img = floor(p->age / p->life * nf);
		else if (t->animate)
			img = p->img + p->age;
		double ang = p->ang + (t->ang_relative ? p->dir : 0);
		draw_sprite_ext_(t->sprite, img, p->x, p->y, t->xscale * p->size, t->yscale * p->size, ang,
		                 t->color, t->alpha);
	}
}

void particles_clear_all(void)
{
	for (int s = 0; s < nsystems; s++)
		systems[s].nparts = 0;
}

const Builtin particle_builtins[] = {
	REG(part_type_create), REG(part_type_destroy), REG(part_type_sprite), REG(part_type_life),
	REG(part_type_scale), REG(part_type_size), REG(part_type_speed), REG(part_type_direction),
	REG(part_type_orientation), REG(part_type_gravity), REG(part_type_alpha1), REG(part_type_colour1),
	{ "part_type_color1", bi_part_type_colour1 },
	REG(part_system_create), REG(part_system_destroy), REG(part_system_depth),
	REG(part_system_automatic_update), REG(part_system_automatic_draw),
	REG(part_particles_clear), REG(part_particles_count), REG(part_particles_create),
	REG(part_emitter_create), REG(part_emitter_destroy), REG(part_emitter_region), REG(part_emitter_burst),
	{ NULL, NULL }
};
