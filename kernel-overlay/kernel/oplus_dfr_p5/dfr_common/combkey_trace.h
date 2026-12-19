/* SPDX-License-Identifier: GPL-2.0-only */
#if !defined(_TRACE_MARBLE_COMBKEY_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_MARBLE_COMBKEY_H

#include <linux/tracepoint.h>

#undef TRACE_SYSTEM
#define TRACE_SYSTEM combkey

TRACE_EVENT(combkey_monitor,
	TP_PROTO(long time_ms, int app_id, const char *log_tag,
		 const char *event_id, const char *key_event),
	TP_ARGS(time_ms, app_id, log_tag, event_id, key_event),
	TP_STRUCT__entry(
		__field(long, time_ms)
		__field(int, app_id)
		__string(log_tag, log_tag)
		__string(event_id, event_id)
		__string(key_event, key_event)
	),
	TP_fast_assign(
		__entry->time_ms = time_ms;
		__entry->app_id = app_id;
		__assign_str(log_tag, log_tag);
		__assign_str(event_id, event_id);
		__assign_str(key_event, key_event);
	),
	TP_printk("time_ms=%ld app_id=%d tag=%s event=%s key=%s",
		  __entry->time_ms, __entry->app_id, __get_str(log_tag),
		  __get_str(event_id), __get_str(key_event))
);

#endif /* _TRACE_MARBLE_COMBKEY_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE combkey_trace
#include <trace/define_trace.h>
