/* #1592: the WINC driver sources include Util/TestHooks.h. Forward to the REAL
 * header, so the host tests compile the hooks exactly as the firmware does
 * (every switch on by default; -DDAQIFI_HOOK_WINC_FAULT=0 tests the build
 * without them). */
#include "../../../../../firmware/src/Util/TestHooks.h"
