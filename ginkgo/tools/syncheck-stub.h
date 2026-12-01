#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
typedef uintptr_t vm_offset_t; typedef size_t vm_size_t; typedef int kern_return_t; typedef int wait_result_t;
typedef struct thread *thread_t; typedef void (*thread_continue_t)(void *, wait_result_t);
typedef void *DTEntry;
#define KERN_SUCCESS 0
#define kSuccess 0
#define THREAD_UNINT 0
#define THREAD_CONTINUE_NULL ((thread_continue_t)0)
#define NSEC_PER_MSEC 1000000ull
#define NSEC_PER_SEC 1000000000ull
#define EINVAL 22
#define EBUSY 16
#define EIO 5
#define ETIMEDOUT 60
#define ENODEV 19
#define MIN(a,b) ((a)<(b)?(a):(b))
#define __unused __attribute__((unused))
int printf(const char *, ...) __attribute__((format(printf,1,2)));
void delay(int); void bzero(void *, size_t); void *memcpy(void *, const void *, size_t);
void clock_interval_to_deadline(uint32_t, uint32_t, uint64_t *); void nanoseconds_to_deadline(uint64_t, uint64_t *);
int assert_wait_deadline(void *, int, uint64_t); int thread_block(thread_continue_t);
uint64_t mach_absolute_time(void); void absolutetime_to_nanoseconds(uint64_t, uint64_t *);
thread_t current_thread(void);
int PE_parse_boot_argn(const char *, void *, int);
int SecureDTLookupEntry(void *, const char *, DTEntry *); int SecureDTGetProperty(DTEntry, const char *, const void **, unsigned int *);
