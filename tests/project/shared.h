#pragma once

#ifdef __cplusplus
extern "C" {
#endif
extern int shared_total;
int other_value(void);
int other_seed(void *anything);
#ifdef __cplusplus
}
#endif

static inline int header_value(void) { return 1; }

#ifdef __cplusplus
struct Thing
{
    int base;
    int method() const;
};

int logic_compute();
int logic_calls();
int logic_table();
int logic_local();
int logic_extra();
int logic_header();
int logic_spin(int value);
int logic_constructed();
int helper_calls();
int rich_value();
int rich_calls();
int logic_thread_local();
int helper_value();
int uses_shlib();
void logic_crash(int *pointer);
#endif
