/* SPDX-License-Identifier: GPL-2.0-only */
#if !defined(_TRACE_MARBLE_FDLEAK_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_MARBLE_FDLEAK_H

#include <linux/tracepoint.h>

#undef TRACE_SYSTEM
#define TRACE_SYSTEM fdleak

TRACE_EVENT(oplus_fdleak,
	TP_PROTO(long time_ms, int app_id, const char *log_tag,
		 const char *event_id, pid_t pid, const char *comm, int fd_count),
	TP_ARGS(time_ms, app_id, log_tag, event_id, pid, comm, fd_count),
	TP_STRUCT__entry(
		__field(long, time_ms)
		__field(int, app_id)
		__string(log_tag, log_tag)
		__string(event_id, event_id)
		__field(pid_t, pid)
		__string(comm, comm)
		__field(int, fd_count)
	),
	TP_fast_assign(
		__entry->time_ms = time_ms;
		__entry->app_id = app_id;
		__assign_str(log_tag, log_tag);
		__assign_str(event_id, event_id);
		__entry->pid = pid;
		__assign_str(comm, comm);
		__entry->fd_count = fd_count;
	),
	TP_printk("time_ms=%ld app_id=%d tag=%s event=%s pid=%d comm=%s fds=%d",
		  __entry->time_ms, __entry->app_id, __get_str(log_tag),
		  __get_str(event_id), __entry->pid, __get_str(comm),
		  __entry->fd_count)
);

#endif /* _TRACE_MARBLE_FDLEAK_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE fdleak_trace
#include <trace/define_trace.h>
