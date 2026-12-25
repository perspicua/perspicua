/*
 * cpu.h - Identity of the running CPU core.
 */

#ifndef PERSPICUA_ARCH_CPU_H
#define PERSPICUA_ARCH_CPU_H

#ifdef CONFIG_NR_CPUS
    #define CPU_MAX_CORES CONFIG_NR_CPUS
#else
    #define CPU_MAX_CORES 4
#endif

// The Cortex-A72's line size, in bytes.
#define CPU_CACHE_LINE 64

// The calling core's index, always below CPU_MAX_CORES.
static inline int cpu_id(void)
{
    unsigned long mpidr;
    asm volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    return (int)(mpidr & 0xFF) % CPU_MAX_CORES;
}

#endif // PERSPICUA_ARCH_CPU_H
