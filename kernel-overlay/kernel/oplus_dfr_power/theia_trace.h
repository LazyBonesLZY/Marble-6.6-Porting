/* SPDX-License-Identifier: GPL-2.0-only */
#if !defined(_TRACE_MARBLE_THEIA_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_MARBLE_THEIA_H

#include <linux/tracepoint.h>

#undef TRACE_SYSTEM
#define TRACE_SYSTEM theia

TRACE_EVENT(black_screen_monitor,
	TP_PROTO(long time_ms, int app_id, const char *log_tag, const char *event_id,
		 const char *log_type, const char *error_id, int error_count,
		 int ss_pid, const char *stages),
	TP_ARGS(time_ms, app_id, log_tag, event_id, log_type, error_id,
		error_count, ss_pid, stages),
	TP_STRUCT__entry(
		__field(long, time_ms)
		__field(int, app_id)
		__string(log_tag, log_tag)
		__string(event_id, event_id)
		__string(log_type, log_type)
		__string(error_id, error_id)
		__field(int, error_count)
		__field(int, ss_pid)
		__string(stages, stages)
	),
	TP_fast_assign(
		__entry->time_ms = time_ms;
		__entry->app_id = app_id;
		__assign_str(log_tag, log_tag);
		__assign_str(event_id, event_id);
		__assign_str(log_type, log_type);
		__assign_str(error_id, error_id);
		__entry->error_count = error_count;
		__entry->ss_pid = ss_pid;
		__assign_str(stages, stages);
	),
	TP_printk("time_ms=%ld app_id=%d tag=%s event=%s type=%s err=%s cnt=%d ss_pid=%d stages=%s",
		  __entry->time_ms, __entry->app_id, __get_str(log_tag),
		  __get_str(event_id), __get_str(log_type), __get_str(error_id),
		  __entry->error_count, __entry->ss_pid, __get_str(stages))
);

TRACE_EVENT(bright_screen_monitor,
	TP_PROTO(long time_ms, int app_id, const char *log_tag, const char *event_id,
		 const char *log_type, const char *error_id, int error_count,
		 int ss_pid, const char *stages),
	TP_ARGS(time_ms, app_id, log_tag, event_id, log_type, error_id,
		error_count, ss_pid, stages),
	TP_STRUCT__entry(
		__field(long, time_ms)
		__field(int, app_id)
		__string(log_tag, log_tag)
		__string(event_id, event_id)
		__string(log_type, log_type)
		__string(error_id, error_id)
		__field(int, error_count)
		__field(int, ss_pid)
		__string(stages, stages)
	),
	TP_fast_assign(
		__entry->time_ms = time_ms;
		__entry->app_id = app_id;
		__assign_str(log_tag, log_tag);
		__assign_str(event_id, event_id);
		__assign_str(log_type, log_type);
		__assign_str(error_id, error_id);
		__entry->error_count = error_count;
		__entry->ss_pid = ss_pid;
		__assign_str(stages, stages);
	),
	TP_printk("time_ms=%ld app_id=%d tag=%s event=%s type=%s err=%s cnt=%d ss_pid=%d stages=%s",
		  __entry->time_ms, __entry->app_id, __get_str(log_tag),
		  __get_str(event_id), __get_str(log_type), __get_str(error_id),
		  __entry->error_count, __entry->ss_pid, __get_str(stages))
);

#endif /* _TRACE_MARBLE_THEIA_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE theia_trace
#include <trace/define_trace.h>
