#pragma once

#include <ArduinoJson.h>

// Single contiguous block captured after boot HTTPS. History JSON allocates
// inside it so the heap hole stays intact for the next mbedtls_ssl_setup.
ArduinoJson::Allocator *jsonArenaAllocator(void);
void jsonArenaReset(void);
