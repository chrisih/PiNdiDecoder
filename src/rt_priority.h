#pragma once
/* Real-time priority for HDMI presentation threads (C and C++).
 * PINDI_RT_PRIORITY selects the SCHED_FIFO priority (1-49, default 10);
 * 0 keeps normal scheduling. Failure (no CAP_SYS_NICE, RT cgroup limits)
 * is logged and playback continues with normal scheduling. */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline void pindi_rt_presentation_thread(const char *who) {
    const char *setting = getenv("PINDI_RT_PRIORITY");
    long priority = 10;
    if (setting && *setting) {
        char *end = NULL;
        const long value = strtol(setting, &end, 10);
        if (end && *end == '\0' && value >= 0 && value <= 49) {
            priority = value;
        } else {
            fprintf(stderr, "%s ignoring PINDI_RT_PRIORITY=%s; expected 0-49\n", who, setting);
        }
    }
    if (priority == 0) return;
    struct sched_param param;
    memset(&param, 0, sizeof(param));
    param.sched_priority = (int)priority;
    const int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (rc != 0) {
        fprintf(stderr, "%s SCHED_FIFO %ld unavailable (%s); normal scheduling\n", who, priority, strerror(rc));
    } else {
        fprintf(stderr, "%s presentation thread SCHED_FIFO %ld\n", who, priority);
    }
}
