#ifndef NOVUS_PANIC_H
#define NOVUS_PANIC_H

/* Stop the machine: log an allowlisted stop code, paint the blue screen and
 * park every core. Free-form detail is never read or reported. */
void kpanic(const char *code, const char *detail) __attribute__((noreturn));

/* Tell other cores to park even when an exception owns the stop screen. */
void kpanic_mark_raised(void);

/* True once any core has panicked; the timer path parks instead of
 * scheduling. */
int kpanic_raised(void);

#endif /* NOVUS_PANIC_H */
