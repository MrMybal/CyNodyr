#pragma once

// Private implementation instrumentation. No CyInsightLib type enters CyNodyr's public ABI.
#if defined(CYNODYR_TRACE_ENABLED) && CYNODYR_TRACE_ENABLED
#include <CyInsightLib/Macros.hpp>
#if !CYINSIGHTLIB_ENABLED
#error CYNODYR_TRACE requires an enabled common CyInsightLib runtime
#endif

#define CYNODYR_SCOPE(name) CYI_SCOPE("CyNodyr/" name)
#define CYNODYR_COUNT(id, value) CYI_COUNTER_ADD(::cynodyr::trace::id, value)
#define CYNODYR_VALUE(id, value) CYI_VALUE_SET(::cynodyr::trace::id, value)
#define CYNODYR_EVENT(name) CYI_EVENT("CyNodyr/" name)
#define CYNODYR_LOG(level, category, message) CYI_LOG(level, "CyNodyr/" category, message)
#define CYNODYR_THREAD(name) CYI_THREAD_NAME("CyNodyr/" name)

namespace cynodyr::trace {
CYI_COUNTER_DEFINE(datagramsSent, "CyNodyr/Transport/DatagramsSent", "datagrams");
CYI_COUNTER_DEFINE(bytesSent, "CyNodyr/Transport/DatagramBytesSent", "bytes");
CYI_COUNTER_DEFINE(bytesReceived, "CyNodyr/Transport/DatagramBytesReceived", "bytes");
CYI_COUNTER_DEFINE(rpcsExecuted, "CyNodyr/Rpc/Executed", "calls");
CYI_COUNTER_DEFINE(violations, "CyNodyr/Server/Violations", "frames");
CYI_COUNTER_DEFINE(dbSubmitted, "CyNodyr/Database/Submitted", "jobs");
CYI_COUNTER_DEFINE(dbCompleted, "CyNodyr/Database/Completed", "jobs");
CYI_COUNTER_DEFINE(dbRefused, "CyNodyr/Database/Refused", "jobs");
CYI_VALUE_DEFINE(serverEntities, "CyNodyr/Server/Entities", "entities", UInt64);
CYI_VALUE_DEFINE(dbQueueDepth, "CyNodyr/Database/QueueDepth", "jobs", UInt64);
} // namespace cynodyr::trace
#else
// Arguments disappear too: disabled tracing cannot change program behavior.
#define CYNODYR_SCOPE(...) ((void)0)
#define CYNODYR_COUNT(...) ((void)0)
#define CYNODYR_VALUE(...) ((void)0)
#define CYNODYR_EVENT(...) ((void)0)
#define CYNODYR_LOG(...) ((void)0)
#define CYNODYR_THREAD(...) ((void)0)
#endif
