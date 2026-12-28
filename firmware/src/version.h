/*! @file version.h
 * @brief Firmware and hardware version information
 *
 * Single source of truth for version strings across all board variants.
 * Update these values when releasing new versions.
 */

#ifndef __VERSION_H__
#define __VERSION_H__

#ifdef __cplusplus
extern "C" {
#endif

//! Hardware revision string
#define HARDWARE_REVISION "2.0.0"

//! Firmware revision string
#define FIRMWARE_REVISION "3.10.0"

/* #1767: which tool built this image, reported as identity.build in
 * CONF:CAP:JSON?. tools/release/cut_release.sh adds DAQIFI_BUILD_KIND=1 to
 * its build. Nothing committed may define it: check_build_config.py refuses it
 * in the project file and tests/host check-1767-build-kind refuses a #define
 * in firmware/src, so a build that skipped the tool says "development". "release" means built and verified by the
 * release tool, not that it was published. */
#if !defined(DAQIFI_BUILD_KIND)
#define DAQIFI_BUILD_KIND_STR "development"
#elif (DAQIFI_BUILD_KIND) == 1
#define DAQIFI_BUILD_KIND_STR "release"
/* An #if compares values, so `0||1` or `(1)` would also pass it. The spelling
 * of the value must be the single character 1: its string is 2 bytes. */
#define DAQIFI_BUILD_KIND_TEXT_(x) #x
#define DAQIFI_BUILD_KIND_TEXT(x) DAQIFI_BUILD_KIND_TEXT_(x)
_Static_assert(sizeof(DAQIFI_BUILD_KIND_TEXT(DAQIFI_BUILD_KIND)) == 2u,
               "DAQIFI_BUILD_KIND must be absent (development) or exactly 1 (release)");
#else
#error "DAQIFI_BUILD_KIND must be absent (development) or exactly 1 (release)"
#endif

#ifdef __cplusplus
}
#endif

#endif /* __VERSION_H__ */
