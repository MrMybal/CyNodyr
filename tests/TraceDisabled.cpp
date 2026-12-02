#include "../src/Trace.h"
#include "TraceSession.h"

int main() {
    cynodyr::support::TraceSession session;
    int evaluations = 0;
    CYNODYR_SCOPE(++evaluations);
    CYNODYR_COUNT(missingMetric, ++evaluations);
    CYNODYR_VALUE(missingMetric, ++evaluations);
    CYNODYR_EVENT(++evaluations);
    CYNODYR_LOG(Warning, ++evaluations, ++evaluations);
    CYNODYR_THREAD(++evaluations);
    return evaluations == 0 ? 0 : 1;
}
