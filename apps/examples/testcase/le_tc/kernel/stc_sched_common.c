/****************************************************************************
 *
 * Copyright 2026 Samsung Electronics All Rights Reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND,
 * either express or implied. See the License for the specific
 * language governing permissions and limitations under the License.
 *
 ****************************************************************************/

/// @file stc_sched_common.c

/// @brief Shared harness for scheduling scenario test cases

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <tinyara/config.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sched.h>

#include "stc_sched_common.h"

/****************************************************************************
 * Private Data
 ****************************************************************************/

#ifdef CONFIG_SMP
#define STC_COUNTER_CPUS CONFIG_SMP_NCPUS
#else
#define STC_COUNTER_CPUS 1
#endif

/* Each worker publishes cumulative counts. The controller only reads them
 * while workers are running. Alignment keeps independent writers apart.
 */

struct stc_worker_s {
	uint32_t count[STC_COUNTER_CPUS];
	bool setup_failed;
	bool exited;
} __attribute__((aligned(STC_CACHELINE)));

static struct stc_worker_s g_worker[STC_MAX_WORKERS];

/* Stable copy taken at the end of the measurement window.  The oracles read
 * this, never the live counters, so that a worker still running during
 * teardown cannot change a value that has already been evaluated.
 */

static uint32_t g_snapshot[STC_MAX_WORKERS];

/* Worker run gate and exit accounting. */

static bool g_run;

/* Workload parameters are fixed before any worker is created.
 */

static int g_policy;
static struct stc_pin_result_s *g_pin_results;
#ifdef CONFIG_SMP
static sem_t *g_pin_ready;
#endif
static bool g_sample_cpu;

/* Per worker parameters, resolved from the workload before any worker is
 * created so that a worker never has to dereference the caller's structure.
 */

static int g_prio[STC_MAX_WORKERS];
static cpu_set_t g_mask[STC_MAX_WORKERS];
static bool g_has_mask[STC_MAX_WORKERS];

/* The controller evaluates each window against the mask in effect for it.
 */

static cpu_set_t g_allowed[STC_MAX_WORKERS];

static uint32_t g_cpuobs_violations[STC_MAX_WORKERS];
static uint32_t g_cpuobs_seen[STC_MAX_WORKERS];

/* Caller priority saved across a start and finish pair. */

static struct sched_param g_saved_param;
static bool g_prio_restore;

/* PIDs of the created workers, for teardown. */

static pid_t g_pid[STC_MAX_WORKERS];

/****************************************************************************
 * Private Functions
 ****************************************************************************/

#ifdef CONFIG_SMP
static void stc_record_pin(struct stc_pin_result_s *pin, cpu_set_t mask, int cpu)
{
	bool acquired = __atomic_load_n(&pin->acquired, __ATOMIC_RELAXED);

	if (CPU_ISSET(cpu, &mask)) {
		if (!acquired) {
			__atomic_store_n(&pin->acquired, true, __ATOMIC_RELEASE);
			if (g_pin_ready) {
				(void)sem_post(g_pin_ready);
			}
		}
	} else if (acquired) {
		if (pin->after_target == 0) {
			pin->first_off_cpu = cpu;
		}
		pin->after_target++;
	} else {
		pin->before_target++;
	}
}
#endif

/****************************************************************************
 * Name: stc_spin_worker
 *
 * Description:
 *   Applies its own scheduling policy and affinity, then increments its
 *   private counter until the harness clears the run gate.
 *
 *   Fairness workers spin without system calls. Placement workers sample
 *   sched_getcpu() on each iteration. Neither prints inside the loop.
 *
 * Input Parameters:
 *   argv[1] - decimal index of this worker's counter slot
 *
 ****************************************************************************/

static int stc_spin_worker(int argc, char *argv[])
{
	struct sched_param param;
	uint32_t counts[STC_COUNTER_CPUS] = { 0 };
	int cpu = 0;
	int policy_ret;
	int affinity_ret = OK;
	int idx;
#ifdef CONFIG_SMP
	struct stc_pin_result_s *pin;
#endif

	if (argc < 2) {
		return ERROR;
	}

	idx = atoi(argv[1]);
	if (idx < 0 || idx >= STC_MAX_WORKERS) {
		return ERROR;
	}

	/* Apply the requested policy at this worker's priority. */

	param.sched_priority = g_prio[idx];
	policy_ret = sched_setscheduler(0, g_policy, &param);

#ifdef CONFIG_SMP
	pin = g_pin_results ? &g_pin_results[idx] : NULL;
	if (g_has_mask[idx]) {
		cpu_set_t mask = g_mask[idx];
		affinity_ret = sched_setaffinity(0, sizeof(mask), &mask);
		if (pin) {
			/* Read the CPU before readback, blocking or printing can reschedule us. */
			pin->first_cpu = sched_getcpu();
			pin->policy_ret = policy_ret;
			pin->set_ret = affinity_ret;
			pin->get_ret = sched_getaffinity(0, sizeof(mask), &pin->effective_mask);
			if (affinity_ret == OK && pin->first_cpu >= 0 && pin->first_cpu < STC_COUNTER_CPUS) {
				stc_record_pin(pin, mask, pin->first_cpu);
			}
		}
	}
#endif

	g_worker[idx].setup_failed = policy_ret != OK || affinity_ret != OK;
	if (!g_worker[idx].setup_failed) {
		while (__atomic_load_n(&g_run, __ATOMIC_RELAXED)) {
#ifdef CONFIG_SMP
			if (g_sample_cpu) {
				cpu = sched_getcpu();
				if (cpu < 0 || cpu >= STC_COUNTER_CPUS) {
					continue;
				}
				if (pin) {
					stc_record_pin(pin, g_mask[idx], cpu);
				}
			}
#endif
			__atomic_store_n(&g_worker[idx].count[cpu], ++counts[cpu], __ATOMIC_RELAXED);
		}
	}

	__atomic_store_n(&g_worker[idx].exited, true, __ATOMIC_RELEASE);
	return OK;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: stc_ncpus
 ****************************************************************************/

int stc_ncpus(void)
{
#ifdef CONFIG_SMP
	int ncpus = sched_getcpucount();

	return (ncpus > 0) ? ncpus : 1;
#else
	return 1;
#endif
}

/****************************************************************************
 * Name: stc_workload_init
 ****************************************************************************/

void stc_workload_init(struct stc_workload_s *wl, int nworkers, int priority,
		       int policy)
{
	if (wl == NULL) {
		return;
	}

	memset(wl, 0, sizeof(struct stc_workload_s));
	wl->nworkers = nworkers;
	wl->priority = priority;
	wl->policy = policy;
	wl->window_ms = STC_WINDOW_MS;

#ifdef CONFIG_SMP
	wl->affinity = STC_ALL_CPUS_AFFINITY;
	wl->pinned = true;	/* Apply the affinity by default */
#endif
}

/****************************************************************************
 * Name: stc_workload_start
 ****************************************************************************/

int stc_workload_start(const struct stc_workload_s *wl)
{
	struct sched_param boosted;
	char idxbuf[STC_MAX_WORKERS][8];
	char *argv[2];
	int top;
	int i;

	if (wl == NULL || wl->nworkers <= 0 || wl->nworkers > STC_MAX_WORKERS) {
		return ERROR;
	}

	/* Resolve every per worker parameter now, so that a worker never has
	 * to reach back into the caller's structure.
	 */

	g_policy = wl->policy;
	g_pin_results = wl->pin_results;
#ifdef CONFIG_SMP
	g_pin_ready = wl->pin_ready;
#endif
	g_sample_cpu = wl->sample_cpu;

	top = wl->priority;

	for (i = 0; i < STC_MAX_WORKERS; i++) {
		g_prio[i] = wl->priority;
		g_mask[i] = wl->affinity;
		g_has_mask[i] = wl->pinned;
		g_allowed[i] = wl->pinned ? wl->affinity : 0;
	}

	for (i = 0; i < wl->nworkers; i++) {
		if (wl->priorities != NULL) {
			g_prio[i] = wl->priorities[i];
			if (g_prio[i] > top) {
				top = g_prio[i];
			}
		}

		if (wl->affinities != NULL) {
			g_mask[i] = wl->affinities[i];
			g_has_mask[i] = (wl->affinities[i] != 0);
			g_allowed[i] = wl->affinities[i];
		}
	}

	if (g_pin_results) {
		memset(g_pin_results, 0, wl->nworkers * sizeof(*g_pin_results));
		for (i = 0; i < wl->nworkers; i++) {
			g_pin_results[i].policy_ret = -EAGAIN;
			g_pin_results[i].set_ret = -EAGAIN;
			g_pin_results[i].get_ret = -EAGAIN;
			g_pin_results[i].first_cpu = -1;
			g_pin_results[i].first_off_cpu = -1;
		}
	}

	memset(g_worker, 0, sizeof(g_worker));
	memset(g_snapshot, 0, sizeof(g_snapshot));
	memset(g_cpuobs_violations, 0, sizeof(g_cpuobs_violations));
	memset(g_cpuobs_seen, 0, sizeof(g_cpuobs_seen));
	memset(g_pid, 0, sizeof(g_pid));
	__atomic_store_n(&g_run, true, __ATOMIC_RELEASE);

	/* Lift the harness above the highest priority in the workload.  A
	 * harness at or below the workload competes with the thing it is
	 * measuring.
	 */

	g_prio_restore = false;

	if (sched_getparam(0, &g_saved_param) == OK) {
		boosted.sched_priority = top + STC_HARNESS_BOOST;
		if (boosted.sched_priority > SCHED_PRIORITY_MAX) {
			boosted.sched_priority = SCHED_PRIORITY_MAX;
		}

		if (sched_setparam(0, &boosted) == OK) {
			g_prio_restore = true;
		}
	}

	for (i = 0; i < wl->nworkers; i++) {
		snprintf(idxbuf[i], sizeof(idxbuf[i]), "%d", i);
		argv[0] = idxbuf[i];
		argv[1] = NULL;

		g_pid[i] = task_create("stcwrk", g_prio[i],
				       STC_WORKER_STACKSIZE, stc_spin_worker,
				       (char * const *)argv);
		if (g_pid[i] < 0) {
			return ERROR;
		}
	}

	usleep(STC_WARMUP_MS * 1000);
	if (g_pin_results) {
		for (i = 0; i < wl->nworkers; i++) {
			g_pin_results[i].acquired_in_warmup =
				__atomic_load_n(&g_pin_results[i].acquired, __ATOMIC_ACQUIRE);
		}
	}

	return OK;
}

/****************************************************************************
 * Name: stc_workload_sample
 ****************************************************************************/

void stc_workload_sample(int window_ms)
{
	int window = (window_ms > 0) ? window_ms : STC_WINDOW_MS;
	uint32_t before[STC_MAX_WORKERS][STC_COUNTER_CPUS];
	int slots = g_sample_cpu ? STC_COUNTER_CPUS : 1;
	int i;
	int cpu;

	for (i = 0; i < STC_MAX_WORKERS; i++) {
		for (cpu = 0; cpu < slots; cpu++) {
			before[i][cpu] = __atomic_load_n(&g_worker[i].count[cpu], __ATOMIC_RELAXED);
		}
	}

	usleep(window * 1000);

	for (i = 0; i < STC_MAX_WORKERS; i++) {
		g_snapshot[i] = 0;
		g_cpuobs_seen[i] = 0;
		g_cpuobs_violations[i] = 0;
		for (cpu = 0; cpu < slots; cpu++) {
			uint32_t end = __atomic_load_n(&g_worker[i].count[cpu], __ATOMIC_RELAXED);
			uint32_t delta = end - before[i][cpu];

			g_snapshot[i] += delta;
			if (g_sample_cpu && delta != 0) {
				uint32_t bit = 1u << cpu;
				g_cpuobs_seen[i] |= bit;
				if (g_allowed[i] && !(g_allowed[i] & bit)) {
					g_cpuobs_violations[i] += delta;
				}
			}
		}
	}
}

/****************************************************************************
 * Name: stc_workload_finish
 ****************************************************************************/

int stc_workload_finish(int nworkers)
{
	int ret = OK;
	int waited = 0;
	int i;

	__atomic_store_n(&g_run, false, __ATOMIC_RELEASE);
	for (i = 0; i < nworkers && i < STC_MAX_WORKERS; i++) {
		if (g_pid[i] <= 0) {
			continue;
		}

		/* Give each worker its own grace period: a single hung worker
		 * must not burn the budget of the others, which would
		 * task_delete() them immediately and lose their diagnostics.
		 * The total teardown bound is nworkers * STC_TEARDOWN_MS.
		 */
		waited = 0;
		while (!__atomic_load_n(&g_worker[i].exited, __ATOMIC_ACQUIRE) &&
		       waited < STC_TEARDOWN_MS) {
			usleep(10 * 1000);
			waited += 10;
		}
		if (!__atomic_load_n(&g_worker[i].exited, __ATOMIC_ACQUIRE)) {
			(void)task_delete(g_pid[i]);
			/* task_delete() races a worker that exits right here: if
			 * the worker won the race, its TCB is already gone and
			 * task_delete() fails with ESRCH even though it published
			 * its diagnostics and stopped on its own.  Re-read the
			 * flag: report a timeout only if the worker is still
			 * running after the delete attempt. */
			if (!__atomic_load_n(&g_worker[i].exited, __ATOMIC_ACQUIRE)) {
				ret = -ETIMEDOUT;
			}
		} else if (ret == OK && g_worker[i].setup_failed) {
			ret = ERROR;
		}
	}

	if (g_prio_restore) {
		(void)sched_setparam(0, &g_saved_param);
		g_prio_restore = false;
	}

	return ret;
}

/****************************************************************************
 * Name: stc_worker_pid
 ****************************************************************************/

pid_t stc_worker_pid(int idx)
{
	if (idx < 0 || idx >= STC_MAX_WORKERS) {
		return 0;
	}

	return g_pid[idx];
}

/****************************************************************************
 * Name: stc_set_allowed
 ****************************************************************************/

void stc_set_allowed(int idx, cpu_set_t mask)
{
	if (idx < 0 || idx >= STC_MAX_WORKERS) {
		return;
	}

	/* Keep both mask copies in step: g_allowed drives the window
	 * oracle, g_mask drives the worker's loop-side pin recording.
	 * Samples taken after this call are judged against the new mask. */
	g_allowed[idx] = mask;
	g_mask[idx] = mask;
}

/****************************************************************************
 * Name: stc_cpu_violations
 ****************************************************************************/

uint32_t stc_cpu_violations(int idx)
{
	if (idx < 0 || idx >= STC_MAX_WORKERS) {
		return 0;
	}

	return g_cpuobs_violations[idx];
}

/****************************************************************************
 * Name: stc_cpu_seen_mask
 ****************************************************************************/

uint32_t stc_cpu_seen_mask(int idx)
{
	if (idx < 0 || idx >= STC_MAX_WORKERS) {
		return 0;
	}

	return g_cpuobs_seen[idx];
}

/****************************************************************************
 * Name: stc_run_workload
 ****************************************************************************/

int stc_run_workload(const struct stc_workload_s *wl)
{
	int ret;

	if (wl == NULL || wl->nworkers <= 0 || wl->nworkers > STC_MAX_WORKERS) {
		return ERROR;
	}

	ret = stc_workload_start(wl);
	if (ret == OK) {
		stc_workload_sample(wl->window_ms);
	}

	if (stc_workload_finish(wl->nworkers) != OK) {
		ret = ERROR;
	}

	return ret;
}

/****************************************************************************
 * Name: stc_count
 ****************************************************************************/

uint32_t stc_count(int idx)
{
	if (idx < 0 || idx >= STC_MAX_WORKERS) {
		return 0;
	}

	return g_snapshot[idx];
}

/****************************************************************************
 * Name: stc_min
 ****************************************************************************/

uint32_t stc_min(int nworkers)
{
	uint32_t lo = UINT32_MAX;
	int i;

	if (nworkers <= 0 || nworkers > STC_MAX_WORKERS) {
		return 0;
	}

	for (i = 0; i < nworkers; i++) {
		if (g_snapshot[i] < lo) {
			lo = g_snapshot[i];
		}
	}

	return lo;
}

/****************************************************************************
 * Name: stc_min_range
 ****************************************************************************/

uint32_t stc_min_range(int first, int last)
{
	uint32_t lo = UINT32_MAX;
	int i;

	if (first < 0 || last > STC_MAX_WORKERS || first >= last) {
		return 0;
	}

	for (i = first; i < last; i++) {
		if (g_snapshot[i] < lo) {
			lo = g_snapshot[i];
		}
	}

	return lo;
}

/****************************************************************************
 * Name: stc_max
 ****************************************************************************/

uint32_t stc_max(int nworkers)
{
	uint32_t hi = 0;
	int i;

	if (nworkers <= 0 || nworkers > STC_MAX_WORKERS) {
		return 0;
	}

	for (i = 0; i < nworkers; i++) {
		if (g_snapshot[i] > hi) {
			hi = g_snapshot[i];
		}
	}

	return hi;
}

/****************************************************************************
 * Name: stc_sum
 ****************************************************************************/

uint32_t stc_sum(int nworkers)
{
	uint32_t total = 0;
	int i;

	if (nworkers <= 0 || nworkers > STC_MAX_WORKERS) {
		return 0;
	}

	for (i = 0; i < nworkers; i++) {
		total += g_snapshot[i];
	}

	return total;
}

/****************************************************************************
 * Name: stc_fair_pct
 ****************************************************************************/

int stc_fair_pct(int nworkers)
{
	uint32_t lo = stc_min(nworkers);
	uint32_t hi = stc_max(nworkers);

	/* A maximum of zero means no worker ran at all.  Returning zero fails
	 * every threshold, which is the safe direction.
	 */

	if (hi == 0) {
		return 0;
	}

	/* Over a multi-second window the counters reach tens of millions, so
	 * lo * 100 would overflow 32 bits.  Dividing the denominator first
	 * keeps the arithmetic in 32 bits and avoids pulling in the 64 bit
	 * division helper; the small-hi branch preserves accuracy when the
	 * counters are too low for that to work.
	 */

	if (hi >= 100) {
		return (int)(lo / (hi / 100));
	}

	return (int)(lo * 100 / hi);
}

/****************************************************************************
 * Name: stc_report
 ****************************************************************************/

void stc_report(const char *tag, int nworkers)
{
	int i;

	if (nworkers <= 0 || nworkers > STC_MAX_WORKERS) {
		return;
	}

	printf("[%s] workers=%d fairness=%d%% ", tag, nworkers,
	       stc_fair_pct(nworkers));

	for (i = 0; i < nworkers; i++) {
		printf("w%d=%u ", i, (unsigned int)g_snapshot[i]);
	}

	printf("\n");
}
