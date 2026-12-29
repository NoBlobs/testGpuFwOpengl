// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Thalles Campagnani
/*
 * Command line, test list and report.
 *
 *   testGpuFwOpengl[es] [options] <test|group:NAME>... | all | list
 *
 * Every test creates its own EGL display connection and context (unless
 * --keep-device), runs, checks its output on the CPU and destroys them. The
 * exit code is the worst result.
 */
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>
#include <unistd.h>

#include "battery.h"

#ifndef VERSION
#define VERSION "0.1"
#endif

constexpr size_t MAX_RUN = 256;
static struct test tests[MAX_RUN];
static size_t NTESTS;

static void collect(void)
{
	const struct test *const all[] = { tests_render, tests_compute, tests_transfer,
					   tests_texture, tests_sync, tests_system, tests_hwr,
					   tests_present, tests_desktop };

	for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++)
		for (const struct test *t = all[i]; t->name && NTESTS < MAX_RUN; t++)
			tests[NTESTS++] = *t;
}

static void usage(FILE *f)
{
	fprintf(f,
		"usage: " PROG " [options] <test|group:NAME>... | all | list\n"
		"  all runs every test except the hwr, prio, present and desktop groups\n"
		"  (see 'list')\n"
		"  groups: render second compute transfer texture sync memory robust power stress hwr prio\n"
		"          present desktop\n"
		"\n"
		"  -f, --frames N         frames / rounds per test (default per test)\n"
		"  -s, --size WxH         render target size (or N for NxN)\n"
		"  -t, --tris N[K|M]      triangles (pre-ta, bigpb)\n"
		"  -i, --iters N          LCG iterations per pixel / invocation\n"
		"  -g, --groups N         compute workgroups (pre-cdm, indirect)\n"
		"  -S, --seed N           pattern seed (default 1)\n"
		"  -T, --timeout SEC      per-fence timeout (default 60)\n"
		"  -L, --test-timeout SEC abort the run if one test takes longer (exit 2)\n"
		"  -r, --repeat N         run each test N times\n"
		"  -b, --bench N          run each test N times and print min/avg/max times\n"
		"  -p, --priority P       low|medium|high (EGL_IMG_context_priority)\n"
		"  -d, --device N         EGL device index (default: the surfaceless display)\n"
		"  -K, --keep-device      run all the tests on one context (in order)\n"
		"  -I, --idle-ms MS       idle-resume: idle time (default: autosuspend delay + 500)\n"
		"  -D, --dump DIR         write got/expected/diff PPM images of mismatches to DIR\n"
		"  -B, --baseline FILE    compare each result with FILE (\"<test> <RESULT>\" lines);\n"
		"                         the exit code then fails only when a test is worse\n"
		"  -P, --require-preempt  prio-*: fail unless the probes overtake the long job\n"
		"  -k, --keep-going       run the remaining tests after a failure\n"
		"  -j, --json             one JSON line per test, and a summary line, on stdout\n"
		"  -v, --verbose          more output (repeat for more)\n"
		"  -q, --quiet            no diagnostics, only result lines\n"
		"  -V, --version          print the version\n"
		"  -h, --help             this text\n"
		"\n"
		"Exit codes: 0 pass, 1 output mismatch, 2 fence or test timeout, 3 context lost,\n"
		"            4 setup error / bad option, 77 all tests skipped.\n"
		"            With --baseline: 0 unless a test is worse than its baseline.\n");
}

static void list(bool json)
{
	if (json)
		printf("[");
	for (size_t i = 0; i < NTESTS; i++) {
		if (json)
			printf("%s{\"name\":\"%s\",\"group\":\"%s\",\"in_all\":%s,\"desc\":\"%s\"}",
			       i ? "," : "", tests[i].name, tests[i].group,
			       tests[i].in_all ? "true" : "false", tests[i].desc);
		else if (strcmp(tests[i].group, "child"))
			printf("%-15s %-9s %s\n", tests[i].name, tests[i].group, tests[i].desc);
	}
	if (json)
		printf("]\n");
}

static const struct test *find(const char *name)
{
	for (size_t i = 0; i < NTESTS; i++)
		if (!strcmp(name, tests[i].name))
			return &tests[i];
	return nullptr;
}

/* ------------------------------------------------------------ baseline */
/*
 * --baseline FILE: the expected result of each test on a reference stack, one
 * "<test> <PASS|FAIL|SKIP|TIMEOUT|LOST|ERROR>" per line; '#' starts a comment
 * and anything after the result is ignored. Each result is compared with it.
 */
constexpr size_t MAX_BASE = 256;
static struct { char name[32]; char result[8]; } base[MAX_BASE];
static size_t nbase;

static bool baseline_load(const char *path)
{
	FILE *f = fopen(path, "r");
	char line[256];

	if (!f) {
		fprintf(stderr, PROG ": cannot open baseline %s\n", path);
		return false;
	}
	while (fgets(line, sizeof(line), f)) {
		char name[32], res[16];
		char *hash = strchr(line, '#');

		if (hash)
			*hash = '\0';
		if (sscanf(line, "%31s %15s", name, res) != 2)
			continue;
		if (nbase == MAX_BASE)
			break;
		if (strcmp(res, "PASS") && strcmp(res, "FAIL") && strcmp(res, "SKIP") &&
		    strcmp(res, "TIMEOUT") && strcmp(res, "LOST") && strcmp(res, "ERROR")) {
			fprintf(stderr, PROG ": baseline %s: bad result '%s' for %s\n", path, res,
				name);
			fclose(f);
			return false;
		}
		strcpy(base[nbase].name, name);
		strcpy(base[nbase].result, res);
		nbase++;
	}
	fclose(f);
	return true;
}

static const char *baseline_of(const char *test)
{
	for (size_t i = 0; i < nbase; i++)
		if (!strcmp(base[i].name, test))
			return base[i].result;
	return nullptr;
}

/* PASS best, then SKIP, FAIL/ERROR, TIMEOUT, LOST */
static int base_rank(const char *res)
{
	if (!strcmp(res, "PASS"))
		return 0;
	if (!strcmp(res, "SKIP"))
		return 1;
	if (!strcmp(res, "TIMEOUT"))
		return 3;
	if (!strcmp(res, "LOST"))
		return 4;
	return 2;
}

/* ------------------------------------------------------------ option parsing */
static bool parse_u64(const char *s, uint64_t *out, bool suffix)
{
	char *end;
	uint64_t mul = 1;

	errno = 0;
	unsigned long long x = strtoull(s, &end, 0);

	if (errno || end == s || *s == '-')
		return false;
	if (suffix && (*end == 'k' || *end == 'K'))
		mul = 1000, end++;
	else if (suffix && (*end == 'm' || *end == 'M'))
		mul = 1000000, end++;
	if (*end)
		return false;
	*out = (uint64_t)x * mul;
	return true;
}

static bool parse_u32(const char *s, uint32_t *out)
{
	uint64_t x;

	if (!parse_u64(s, &x, false) || x > UINT32_MAX)
		return false;
	*out = (uint32_t)x;
	return true;
}

static bool parse_size(const char *s, uint32_t *w, uint32_t *h)
{
	char buf[32], *x;

	if (strlen(s) >= sizeof(buf))
		return false;
	strcpy(buf, s);
	x = strpbrk(buf, "xX");
	if (!x)
		return parse_u32(buf, w) && (*h = *w, *w > 0);
	*x = '\0';
	return parse_u32(buf, w) && parse_u32(x + 1, h) && *w > 0 && *h > 0;
}

/* ------------------------------------------------------------ test watchdog */
static atomic_uint_fast64_t wd_deadline_ms;     /* 0: no test running */
static const char *_Atomic wd_test;

static int watchdog(void *arg)
{
	bool json = *(const bool *)arg;

	for (;;) {
		struct timespec t = { 0, 200000000L };
		uint64_t d = atomic_load(&wd_deadline_ms);

		nanosleep(&t, nullptr);
		if (d && (uint64_t)now_ms() > d) {
			const char *name = atomic_load(&wd_test);

			if (json)
				printf("{\"test\":\"%s\",\"result\":\"TIMEOUT\",\"code\":2,"
				       "\"detail\":\"test time limit exceeded\"}\n", name);
			else
				printf("TIMEOUT %-15s  test time limit exceeded\n", name);
			fflush(stdout);
			_Exit(R_TIMEOUT);
		}
	}
	return 0;
}

/* ------------------------------------------------------------ run */
/* Worst result first: lost > timeout > mismatch > setup > skip > pass. */
static int severity(enum result r)
{
	switch (r) {
	case R_LOST: return 5;
	case R_TIMEOUT: return 4;
	case R_MISMATCH: return 3;
	case R_SETUP: return 2;
	case R_SKIP: return 1;
	case R_PASS: return 0;
	}
	return 0;
}

static void json_str(const char *s)
{
	putchar('"');
	for (; *s; s++) {
		if (*s == '"' || *s == '\\')
			putchar('\\');
		if ((unsigned char)*s >= 0x20)
			putchar(*s);
	}
	putchar('"');
}

/* `shared` is the context kept between tests with --keep-device, else null. */
static enum result run_one(const struct test *t, const struct opts *o, uint32_t iter,
			   struct gl *shared, double *ms_out)
{
	struct gl own, *v = shared ? shared : &own;
	struct report rep = { 0 };
	double t0 = now_ms();
	enum result r = R_PASS;

	if (o->test_timeout_s) {
		atomic_store(&wd_test, t->name);
		atomic_store(&wd_deadline_ms, (uint64_t)t0 + (uint64_t)o->test_timeout_s * 1000u);
	}
	if (!shared || !v->ctx)
		r = gl_init(v, o);
	if (r == R_PASS) {
		v->test = t->name;
		r = t->fn(v, o, &rep);
		if (r == R_PASS)
			r = gl_check(v, "end");
		v->err = R_PASS;
	}
	if (!shared || v->lost)
		gl_fini(v);
	atomic_store(&wd_deadline_ms, 0);

	double ms = now_ms() - t0;

	if (ms_out)
		*ms_out = ms;
	if (o->json) {
		printf("{\"test\":");
		json_str(t->name);
		printf(",\"group\":");
		json_str(t->group);
		printf(",\"iteration\":%" PRIu32 ",\"result\":", iter);
		json_str(result_name(r));
		printf(",\"code\":%d,\"ms\":%.1f,\"frames\":%" PRIu32 ",\"checked\":%" PRIu64
		       ",\"mismatches\":%" PRIu64 ",\"device\":",
		       (int)r, ms, rep.frames, rep.checked, rep.mismatches);
		json_str(v->renderer);
		printf(",\"detail\":");
		json_str(rep.detail);
		printf("}\n");
	} else {
		printf("%-7s %-15s %9.1f ms  %s\n", result_name(r), t->name, ms, rep.detail);
	}
	fflush(stdout);
	return r;
}

static bool add(const struct test **run, size_t *n, const struct test *t)
{
	if (*n >= MAX_RUN)
		return false;
	run[(*n)++] = t;
	return true;
}

int main(int argc, char **argv)
{
	static const struct option lo[] = {
		{ "frames", required_argument, nullptr, 'f' },
		{ "size", required_argument, nullptr, 's' },
		{ "tris", required_argument, nullptr, 't' },
		{ "iters", required_argument, nullptr, 'i' },
		{ "groups", required_argument, nullptr, 'g' },
		{ "seed", required_argument, nullptr, 'S' },
		{ "timeout", required_argument, nullptr, 'T' },
		{ "test-timeout", required_argument, nullptr, 'L' },
		{ "repeat", required_argument, nullptr, 'r' },
		{ "bench", required_argument, nullptr, 'b' },
		{ "priority", required_argument, nullptr, 'p' },
		{ "device", required_argument, nullptr, 'd' },
		{ "keep-device", no_argument, nullptr, 'K' },
		{ "idle-ms", required_argument, nullptr, 'I' },
		{ "dump", required_argument, nullptr, 'D' },
		{ "baseline", required_argument, nullptr, 'B' },
		{ "keep-going", no_argument, nullptr, 'k' },
		{ "require-preempt", no_argument, nullptr, 'P' },
		{ "json", no_argument, nullptr, 'j' },
		{ "verbose", no_argument, nullptr, 'v' },
		{ "quiet", no_argument, nullptr, 'q' },
		{ "version", no_argument, nullptr, 'V' },
		{ "help", no_argument, nullptr, 'h' },
		{ nullptr, 0, nullptr, 0 },
	};
	char self[512] = "";
	struct opts o = { .device = -1, .self = self };
	const char *baseline = nullptr;
	int c;

	if (readlink("/proc/self/exe", self, sizeof(self) - 1) < 0)
		snprintf(self, sizeof(self), "%s", argv[0]);
	/*
	 * Mesa hides compute shaders from desktop OpenGL when a workgroup holds
	 * fewer than 1024 invocations (256 here); ask for them anyway.
	 */
	if (!GLES)
		setenv("MESA_EXTENSION_OVERRIDE", "+GL_ARB_compute_shader", 0);
	collect();

	while ((c = getopt_long(argc, argv, "f:s:t:i:g:S:T:L:r:b:p:d:KI:D:B:PkjvqVh", lo, nullptr)) !=
	       -1) {
		bool ok = true;

		switch (c) {
		case 'f': ok = parse_u32(optarg, &o.frames); break;
		case 's': ok = parse_size(optarg, &o.width, &o.height); break;
		case 't': ok = parse_u64(optarg, &o.tris, true); break;
		case 'i': ok = parse_u32(optarg, &o.iters); break;
		case 'g': ok = parse_u32(optarg, &o.groups); break;
		case 'S': ok = parse_u32(optarg, &o.seed); break;
		case 'T': ok = parse_u32(optarg, &o.timeout_s); break;
		case 'L': ok = parse_u32(optarg, &o.test_timeout_s); break;
		case 'r': ok = parse_u32(optarg, &o.repeat); break;
		case 'b': ok = parse_u32(optarg, &o.bench) && o.bench > 0; break;
		case 'p':
			if (!strcmp(optarg, "low"))
				o.priority = PRIO_LOW;
			else if (!strcmp(optarg, "medium"))
				o.priority = PRIO_MEDIUM;
			else if (!strcmp(optarg, "high"))
				o.priority = PRIO_HIGH;
			else
				ok = false;
			break;
		case 'd': {
			uint32_t d;

			ok = parse_u32(optarg, &d) && d <= INT32_MAX;
			o.device = ok ? (int)d : -1;
			break;
		}
		case 'K': o.keep_device = true; break;
		case 'I': ok = parse_u32(optarg, &o.idle_ms); break;
		case 'D': o.dump = optarg; break;
		case 'B': baseline = optarg; break;
		case 'P': o.require_preempt = true; break;
		case 'k': o.keep_going = true; break;
		case 'j': o.json = true; break;
		case 'v': o.verbose++; break;
		case 'q': o.verbose = -1; break;
		case 'V': printf(PROG " %s\n", VERSION); return 0;
		case 'h': usage(stdout); return 0;
		default: usage(stderr); return R_SETUP;
		}
		if (!ok) {
			fprintf(stderr, PROG ": bad value for -%c: %s\n", c, optarg);
			return R_SETUP;
		}
	}
	if (optind >= argc) {
		usage(stderr);
		return R_SETUP;
	}
	if (baseline && !baseline_load(baseline))
		return R_SETUP;

	/* the tests to run, in command-line order */
	static const struct test *run[MAX_RUN];
	size_t n = 0;

	for (int a = optind; a < argc; a++) {
		if (!strcmp(argv[a], "list")) {
			list(o.json);
			return 0;
		}
		if (!strcmp(argv[a], "all")) {
			for (size_t i = 0; i < NTESTS; i++)
				if (tests[i].in_all)
					add(run, &n, &tests[i]);
			continue;
		}
		if (!strncmp(argv[a], "group:", 6)) {
			bool any = false;

			for (size_t i = 0; i < NTESTS; i++)
				if (!strcmp(tests[i].group, argv[a] + 6)) {
					add(run, &n, &tests[i]);
					any = true;
				}
			if (!any) {
				fprintf(stderr, PROG ": unknown group '%s'\n", argv[a] + 6);
				return R_SETUP;
			}
			continue;
		}
		const struct test *t = find(argv[a]);

		if (!t) {
			fprintf(stderr, PROG ": unknown test '%s' (try '" PROG " list')\n", argv[a]);
			return R_SETUP;
		}
		add(run, &n, t);
	}

	thrd_t wd;

	if (o.test_timeout_s && thrd_create(&wd, watchdog, &o.json) == thrd_success)
		thrd_detach(wd);

	enum result worst = R_PASS;
	uint32_t count[6] = { 0 };      /* pass, mismatch, timeout, lost, setup, skip */
	struct { const char *name; uint32_t pass, total; } grps[16];
	size_t ngrps = 0;
	static struct gl shared;
	uint32_t reps = o.bench ? o.bench : OPT(o.repeat, 1);
	bool stop = false;
	uint32_t bsame = 0, bbetter = 0, bworse = 0, bnone = 0;
	enum result bworst = R_PASS;

	for (size_t i = 0; i < n && !stop; i++) {
		double tmin = 1e30, tmax = 0, tsum = 0;
		size_t gi = 0;

		while (gi < ngrps && strcmp(grps[gi].name, run[i]->group))
			gi++;
		if (gi == ngrps && ngrps < 16) {
			grps[ngrps].name = run[i]->group;
			grps[ngrps].pass = 0;
			grps[ngrps].total = 0;
			ngrps++;
		}

		for (uint32_t it = 0; it < reps; it++) {
			double ms;
			enum result r = run_one(run[i], &o, it, o.keep_device ? &shared : nullptr, &ms);

			count[r == R_SKIP ? 5 : (int)r]++;
			if (baseline) {
				const char *b = baseline_of(run[i]->name), *now = result_name(r);
				const char *change = "same";

				if (!b) {
					bnone++;
					change = "new";
				} else if (!strcmp(b, now)) {
					bsame++;
				} else if (base_rank(now) < base_rank(b)) {
					bbetter++;
					change = "better";
				} else {
					bworse++;
					change = "worse";
					if (severity(r) > severity(bworst))
						bworst = r == R_SKIP ? R_MISMATCH : r;
				}
				if (strcmp(change, "same")) {
					if (o.json)
						printf("{\"baseline_diff\":{\"test\":\"%s\",\"baseline\":\"%s\","
						       "\"result\":\"%s\",\"change\":\"%s\"}}\n",
						       run[i]->name, b ? b : "", now, change);
					else
						printf("BASE    %-15s %s (baseline %s, now %s)\n",
						       run[i]->name, change, b ? b : "none", now);
					fflush(stdout);
				}
			}
			if (gi < ngrps) {
				grps[gi].total++;
				if (r == R_PASS)
					grps[gi].pass++;
			}
			if (severity(r) > severity(worst) && r != R_SKIP)
				worst = r;
			tmin = ms < tmin ? ms : tmin;
			tmax = ms > tmax ? ms : tmax;
			tsum += ms;
			if (r != R_PASS && r != R_SKIP && !o.keep_going) {
				stop = true;
				break;
			}
		}
		if (o.bench && !stop) {
			if (o.json)
				printf("{\"bench\":\"%s\",\"runs\":%u,\"min_ms\":%.1f,\"avg_ms\":%.1f,"
				       "\"max_ms\":%.1f}\n", run[i]->name, reps, tmin, tsum / reps, tmax);
			else
				printf("BENCH   %-15s %u runs: min %.1f ms, avg %.1f ms, max %.1f ms\n",
				       run[i]->name, reps, tmin, tsum / reps, tmax);
		}
	}
	if (o.keep_device)
		gl_fini(&shared);

	int code = worst;

	if (worst == R_PASS && count[5] && !count[0])
		code = R_SKIP;
	if (baseline)
		code = bworst;
	if (o.json) {
		printf("{\"summary\":{\"pass\":%u,\"fail\":%u,\"timeout\":%u,\"lost\":%u,\"error\":%u,"
		       "\"skip\":%u,\"code\":%d,\"groups\":{", count[0], count[1], count[2], count[3],
		       count[4], count[5], code);
		for (size_t gi = 0; gi < ngrps; gi++)
			printf("%s\"%s\":{\"pass\":%u,\"total\":%u}", gi ? "," : "",
			       grps[gi].name, grps[gi].pass, grps[gi].total);
		printf("}");
		if (baseline)
			printf(",\"baseline\":{\"file\":\"%s\",\"same\":%u,\"better\":%u,"
			       "\"worse\":%u,\"new\":%u}", baseline, bsame, bbetter, bworse, bnone);
		printf("}}\n");
	} else if (n > 1) {
		printf("== %u pass, %u fail, %u timeout, %u lost, %u error, %u skip\n", count[0],
		       count[1], count[2], count[3], count[4], count[5]);
		if (ngrps > 1) {
			printf("== groups:");
			for (size_t gi = 0; gi < ngrps; gi++)
				printf(" %s %u/%u", grps[gi].name, grps[gi].pass, grps[gi].total);
			printf("\n");
		}
	}
	if (baseline && !o.json)
		printf("== baseline %s: %u same, %u better, %u worse, %u not in it\n", baseline,
		       bsame, bbetter, bworse, bnone);
	return code;
}
