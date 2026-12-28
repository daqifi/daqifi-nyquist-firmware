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
 * in the project file and tests/host check-1767-build-kind refuses any mention
 * of it in firmware/src outside this file, so a build that skipped the tool
 * says "development". "release" means built and verified by the release tool,
 * not that it was published. Two values compile, absent and 1; anything else
 * (0, 2, empty) is an error. */
#if !defined(DAQIFI_BUILD_KIND)
#define DAQIFI_BUILD_KIND_STR "development"
#elif (DAQIFI_BUILD_KIND) == 1
#define DAQIFI_BUILD_KIND_STR "release"
#else
#error "DAQIFI_BUILD_KIND must be absent (development) or exactly 1 (release)"
#endif

#ifdef __cplusplus
}
#endif

#endif /* __VERSION_H__ */
