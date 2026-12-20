/*
 * TestHooks.h -- #1486: build switches for the test and diagnostic commands
 * that can spoil a session if sent by mistake.
 *
 * Every switch defaults to ON, in every configuration, release included: the
 * hooks help diagnose boards in the field. To leave one out of an image, build
 * with -D<name>=0; its commands then answer -113 like any unknown command.
 *
 *   -DDAQIFI_TEST_HOOKS=0           every family below
 *   -DDAQIFI_HOOK_<family>=0 or =1  one family, whatever the master says
 *
 * docs/RELEASE_PROCESS.md lists what each family can do and which other hooks
 * have no switch, with the reason.
 *
 * TEST A SWITCH ONLY AS `#if HOOK_X()`. In a file that forgot to include this
 * header that is a compile error; `#if HOOK_X` and `#ifdef HOOK_X` would
 * compile there, with the hook silently off. tools/lint/test_hook_switch.py
 * refuses every other form.
 */
#ifndef TEST_HOOKS_H
#define TEST_HOOKS_H

#ifndef DAQIFI_TEST_HOOKS
#define DAQIFI_TEST_HOOKS 1
#endif

#ifndef DAQIFI_HOOK_TEST_PATTERN        /* SYST:STR:TEST:PATtern and its query */
#define DAQIFI_HOOK_TEST_PATTERN DAQIFI_TEST_HOOKS
#endif
#ifndef DAQIFI_HOOK_STREAM_BENCHMARK    /* SYST:STR:BENCHmark and its query */
#define DAQIFI_HOOK_STREAM_BENCHMARK DAQIFI_TEST_HOOKS
#endif
#ifndef DAQIFI_HOOK_DIO_PROBE           /* SYST:DIOProbe:*, HAL/DioProbe.* */
#define DAQIFI_HOOK_DIO_PROBE DAQIFI_TEST_HOOKS
#endif
#ifndef DAQIFI_HOOK_FORCE_5V5           /* SYST:FORce5V5POWer:STATe */
#define DAQIFI_HOOK_FORCE_5V5 DAQIFI_TEST_HOOKS
#endif
#ifndef DAQIFI_HOOK_BQ_DPDM             /* SYST:POWer:BQ:DPDM */
#define DAQIFI_HOOK_BQ_DPDM DAQIFI_TEST_HOOKS
#endif
#ifndef DAQIFI_HOOK_BQ_ILIM             /* SYST:POWer:BQ:ILIM */
#define DAQIFI_HOOK_BQ_ILIM DAQIFI_TEST_HOOKS
#endif
#ifndef DAQIFI_HOOK_WINC_FAULT          /* SYST:DIAGnostic:WINC:FAULT (#1592) */
#define DAQIFI_HOOK_WINC_FAULT DAQIFI_TEST_HOOKS
#endif

#define HOOK_TEST_PATTERN()     (DAQIFI_HOOK_TEST_PATTERN)
#define HOOK_STREAM_BENCHMARK() (DAQIFI_HOOK_STREAM_BENCHMARK)
#define HOOK_DIO_PROBE()        (DAQIFI_HOOK_DIO_PROBE)
#define HOOK_FORCE_5V5()        (DAQIFI_HOOK_FORCE_5V5)
#define HOOK_BQ_DPDM()          (DAQIFI_HOOK_BQ_DPDM)
#define HOOK_BQ_ILIM()          (DAQIFI_HOOK_BQ_ILIM)
#define HOOK_WINC_FAULT()       (DAQIFI_HOOK_WINC_FAULT)

/* In an #if a word such as ON or true reads as 0, so -DDAQIFI_TEST_HOOKS=ON
 * would turn everything off. Here it is a compile error instead. */
#define TEST_HOOKS_ASSERT_0_OR_1(v) \
    _Static_assert((v) == 0 || (v) == 1, #v " must be 0 or 1")
TEST_HOOKS_ASSERT_0_OR_1(DAQIFI_TEST_HOOKS);
TEST_HOOKS_ASSERT_0_OR_1(DAQIFI_HOOK_TEST_PATTERN);
TEST_HOOKS_ASSERT_0_OR_1(DAQIFI_HOOK_STREAM_BENCHMARK);
TEST_HOOKS_ASSERT_0_OR_1(DAQIFI_HOOK_DIO_PROBE);
TEST_HOOKS_ASSERT_0_OR_1(DAQIFI_HOOK_FORCE_5V5);
TEST_HOOKS_ASSERT_0_OR_1(DAQIFI_HOOK_BQ_DPDM);
TEST_HOOKS_ASSERT_0_OR_1(DAQIFI_HOOK_BQ_ILIM);
TEST_HOOKS_ASSERT_0_OR_1(DAQIFI_HOOK_WINC_FAULT);

#endif /* TEST_HOOKS_H */
