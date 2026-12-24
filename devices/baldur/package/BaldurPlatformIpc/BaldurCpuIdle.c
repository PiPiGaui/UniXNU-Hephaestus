// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only this translation unit needs XNU's private processor layout.
#include <kern/processor.h>
#include <kern/recount.h>
#include <machine/machine_routines.h>

uint64_t baldur_cpu_idle_ticks(int cpu);
uint64_t
baldur_cpu_idle_ticks(int cpu)
{
	if (cpu < 0 || cpu > ml_get_max_cpu_number()) return 0;
	processor_t p = cpu_to_processor(cpu);
	if (p == PROCESSOR_NULL) return 0;
	struct recount_usage usage = {};
	uint64_t idle = 0;
	recount_processor_usage(&p->pr_recount, &usage, &idle);
	return idle;
}
