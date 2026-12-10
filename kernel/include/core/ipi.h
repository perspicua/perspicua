/*
 * ipi.h - Interrupts one core sends another, and running a function on another core.
 *
 * An IPI is an ordinary IRQ: a core with interrupts masked takes it only once they are unmasked.
 */

#ifndef PERSPICUA_CORE_IPI_H
#define PERSPICUA_CORE_IPI_H

// Software-generated interrupt numbers, which are also their rows in the IRQ table.
enum ipi {
    IPI_PANIC,      // halt: another core has panicked
    IPI_RESCHEDULE, // an idle core looks for work
    IPI_CALL,       // run the functions smp_call queued
    IPI_PING,       // prove that interrupts are being taken
    IPI_COUNT,
};

typedef void (*smp_call_fn_t)(void *arg);

// One call in flight. Zeroed before its first use, and kept alive and untouched by the caller until
// smp_call_wait returns.
struct smp_call {
    smp_call_fn_t fn;
    void *arg;
    struct smp_call *next;
    int pending;
};

// Claims the IPIs' rows in the IRQ table; before the secondary cores start.
void ipi_init(void);

void ipi_send(int cpu, enum ipi ipi);
void ipi_send_others(enum ipi ipi);

// Returns 0 once cpu takes an interrupt, or -ETIMEDOUT; -EINVAL if it is not online.
int ipi_ping(int cpu, unsigned long timeout_ms);

/*
 * smp_call - Runs fn(arg) on cpu, in an interrupt handler there, and waits for it to return.
 *
 * fn runs with IRQs masked and must not sleep. On the caller's own core it is called directly.
 * Returns -EINVAL if cpu is not online. Returns -EDEADLK, without calling fn, if the caller has
 * IRQs masked or holds a spinlock: the other core may be waiting for either.
 */
int smp_call(int cpu, smp_call_fn_t fn, void *arg);

// The two halves of smp_call. Starting is allowed in any context, and calls to one core run in
// order; -EBUSY if call is still in flight. Waiting has smp_call's rule, and its -EDEADLK.
int smp_call_start(int cpu, struct smp_call *call, smp_call_fn_t fn, void *arg);
int smp_call_wait(struct smp_call *call);

#endif // PERSPICUA_CORE_IPI_H
