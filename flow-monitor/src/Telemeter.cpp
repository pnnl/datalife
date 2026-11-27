// The PORTUS telemeter's client library inside the monitor: see Telemeter.h.
// This file is compiled only with the CMake option PORTUS_TELEMETER.

#include "Telemeter.h"

#include "portus_telemeter_client.h"

int telemeterInterfaceVersion() {
    return portus_telemeter_interface_version();
}
