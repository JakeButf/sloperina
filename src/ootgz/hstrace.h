/* Bounded read-only diagnostics for storage surviving a normal file switch. */
#ifndef HSTRACE_H
#define HSTRACE_H
void hstrace_take(const char *reason);
void hstrace_after_restore(void);
void hstrace_frame(void);
#endif
