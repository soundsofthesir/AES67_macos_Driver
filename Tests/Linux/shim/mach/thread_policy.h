// Linux stand-in for <mach/thread_policy.h>, for the portable test build
// only: what Driver/AudioThreadPriority.cpp asks for. thread_policy_set()
// refuses it all, so the threads keep their normal priority, as on a Mac
// whose kernel refuses.
#pragma once
#include <pthread.h>
#include <stdint.h>

typedef int kern_return_t;
typedef int boolean_t;
typedef int integer_t;
typedef unsigned int natural_t;
typedef natural_t thread_act_t;
typedef natural_t mach_msg_type_number_t;
typedef natural_t thread_policy_flavor_t;
typedef integer_t* thread_policy_t;

#define KERN_SUCCESS 0
#define KERN_NOT_SUPPORTED 46
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif

#define THREAD_STANDARD_POLICY 1
#define THREAD_EXTENDED_POLICY 1
#define THREAD_TIME_CONSTRAINT_POLICY 2
#define THREAD_PRECEDENCE_POLICY 3

typedef struct {
    natural_t no_data;
} thread_standard_policy_data_t;

typedef struct {
    boolean_t timeshare;
} thread_extended_policy_data_t;

typedef struct {
    uint32_t period;
    uint32_t computation;
    uint32_t constraint;
    boolean_t preemptible;
} thread_time_constraint_policy_data_t;

typedef struct {
    integer_t importance;
} thread_precedence_policy_data_t;

#define THREAD_STANDARD_POLICY_COUNT 0
#define THREAD_EXTENDED_POLICY_COUNT 1
#define THREAD_TIME_CONSTRAINT_POLICY_COUNT 4
#define THREAD_PRECEDENCE_POLICY_COUNT 1

static inline thread_act_t pthread_mach_thread_np(pthread_t) { return 0; }

static inline kern_return_t thread_policy_set(thread_act_t, thread_policy_flavor_t, thread_policy_t,
                                              mach_msg_type_number_t) {
    return KERN_NOT_SUPPORTED;
}
