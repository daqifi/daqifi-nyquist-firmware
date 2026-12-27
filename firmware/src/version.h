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
 * its build and nothing else defines it, so a build that skipped the tool
 * can never claim "release". "release" means built and verified by the
 * release tool, not that it was published. */
#if !defined(DAQIFI_BUILD_KIND)
#define DAQIFI_BUILD_KIND_STR "development"
#elif DAQIFI_BUILD_KIND == 1
#define DAQIFI_BUILD_KIND_STR "release"
#else
#error "DAQIFI_BUILD_KIND must be absent (development) or 1 (release)"
#endif

#ifdef __cplusplus
}
#endif

#endif /* __VERSION_H__ */
