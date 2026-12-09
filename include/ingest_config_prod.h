#pragma once

// Prod Ubuntu LAN host — fill before flashing prod.
// Shared by data_ingest + climate_history_fetch + moisture_readings_fetch.
[[maybe_unused]] static const char *INGEST_URL =
    "http://192.168.45.131:8110/api/climate/ingest";
[[maybe_unused]] static const char *HISTORY_URL =
    "http://192.168.45.131:8110/api/climate/history?device_id=smartclock01";
[[maybe_unused]] static const char *MOISTURE_HISTORY_URL =
    "http://192.168.45.131:8110/api/moisture/history?device_id=moisture01";
[[maybe_unused]] static const char *DEVICE_ID = "smartclock01";
[[maybe_unused]] static const char *DEVICE_INGEST_TOKEN =
    "vwObvijjOhGTtXt+LlUA6Pulgs1gkRhsZbfEuzfncb0=";
[[maybe_unused]] static const char *API_ACCESS_TOKEN =
    "UgnIqBgKtFIGNe5lOLj26QZFK5ix1WJ8q6vk5pCYRRc=";
