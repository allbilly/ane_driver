/* The host PMP driver lacks Aurora's ANE exports. Select the upstream
 * optional-provider fallback for ane_perf.o only. */
#undef CONFIG_APPLE_PMP_REPORT
#undef CONFIG_APPLE_PMP_REPORT_MODULE
#include <linux/soc/apple/pmp-report.h>
