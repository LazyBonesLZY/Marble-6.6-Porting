/* SPDX-License-Identifier: GPL-2.0-only */
#if !defined(_TRACE_MARBLE_HANG_WATCHER_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_MARBLE_HANG_WATCHER_H

#include <linux/tracepoint.h>

#undef TRACE_SYSTEM
#define TRACE_SYSTEM hang_watcher

TRACE_EVENT(system_server_hang,
	TP_PROTO(int app_id, const char *log_tag, const char *event_id,
		 long time_ms, const char *comm, long block_s),
	TP_ARGS(app_id, log_tag, event_id, time_ms, comm, block_s),
	TP_STRUCT__entry(
		__field(int, app_id)
		__string(log_tag, log_tag)
		__string(event_id, event_id)
		__field(long, time_ms)
		__string(comm, comm)
		__field(long, block_s)
	),
	TP_fast_assign(
		__entry->app_id = app_id;
		__assign_str(log_tag, log_tag);
		__assign_str(event_id, event_id);
		__entry->time_ms = time_ms;
		__assign_str(comm, comm);
		__entry->block_s = block_s;
	),
	TP_printk("app_id=%d tag=%s event=%s time_ms=%ld comm=%s block_s=%ld",
		  __entry->app_id, __get_str(log_tag), __get_str(event_id),
		  __entry->time_ms, __get_str(comm), __entry->block_s)
);

#endif /* _TRACE_MARBLE_HANG_WATCHER_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE hang_watcher_trace
#include <trace/define_trace.h>
