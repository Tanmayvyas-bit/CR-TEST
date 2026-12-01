#pragma once

// =====================================================================
//  Server endpoints and device credentials
//
//  Override any of these at build time (-D flags) so the API key does not
//  have to live in the repository for a production build.
// =====================================================================

#ifndef API_SERVER
#define API_SERVER "https://chetrika-rayz.onrender.com"
#endif

#ifndef DEVICE_API_KEY
#define DEVICE_API_KEY "cms-device-key-default"
#endif

#define API_DATA_PATH "/api/data?api_key=" DEVICE_API_KEY
#define API_HEARTBEAT_PATH "/api/heartbeat?api_key=" DEVICE_API_KEY
#define API_COMMANDS_PATH "/api/commands"
#define API_FW_CHECK_PATH "/api/iot/firmware/check"
#define API_FW_STATUS_PATH "/api/iot/firmware/status"
