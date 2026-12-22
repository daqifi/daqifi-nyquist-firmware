/*
 * #1536: which interface a START streams on, and whether START or the user
 * chose it.
 *
 * With INTerface 0 (USB, the default), START streams on the connection it came
 * from. A START over WiFi therefore stores 1 in ActiveInterface, and the value
 * stays after STOP. Read later on its own it looks like the user's own
 * INTerface 1, so a START over USB was sent to WiFi. `adopted` keeps the two
 * apart: it is true while the stored value is one START picked by itself.
 *
 * It is RAM only, like ActiveInterface: a restart begins at USB, not adopted.
 *
 * Pure decisions, no FreeRTOS or libscpi, so tests/host compiles the real ones
 * (test_1536_stream_iface_choice.c).
 */
#ifndef STREAM_IFACE_CHOICE_H
#define STREAM_IFACE_CHOICE_H

#include <stdbool.h>
#include "state/runtime/StreamingRuntimeConfig.h"

/* The interface a START from `caller` streams on.
 *
 * `live`: a session is running. Its interface is then kept even if adopted, so
 * a START on the other connection restarts that session where it is, as before,
 * and does not take the stream away from its client. */
static inline StreamingInterface StreamIface_ForStart(StreamingInterface stored,
                                                      bool adopted, bool live,
                                                      StreamingInterface caller)
{
    const bool notChosen = (stored == StreamingInterface_USB) ||
                           (adopted && !live);
    return notChosen ? caller : stored;
}

/* `adopted` once this START has stored `chosen` over `stored`.
 *
 * Only a stored WiFi can be START's own choice. USB is what START takes as
 * "not chosen" anyway, and no START comes from the SD card. */
static inline bool StreamIface_AdoptedAfterStart(StreamingInterface stored,
                                                 bool adopted,
                                                 StreamingInterface chosen)
{
    return (chosen == StreamingInterface_WiFi) &&
           (adopted || stored != StreamingInterface_WiFi);
}

/* `adopted` after a refused START put `original` back over what it had stored.
 *
 * START replaces a stored value only if that value was not the user's choice:
 * USB, or a WiFi START had adopted. So a WiFi that is put back was adopted. */
static inline bool StreamIface_AdoptedAfterRestore(StreamingInterface original)
{
    return original == StreamingInterface_WiFi;
}

#endif /* STREAM_IFACE_CHOICE_H */
