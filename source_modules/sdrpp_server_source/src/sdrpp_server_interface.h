#pragma once
#include <string>

enum {
    SDRPP_SRV_IFACE_CMD_GET_STATUS_JSON, // out = std::string*
    SDRPP_SRV_IFACE_CMD_SET_PARAM,       // in = std::string* (JSON), out = std::string* (JSON result)
    SDRPP_SRV_IFACE_CMD_CONNECT,         // out = bool*
    SDRPP_SRV_IFACE_CMD_DISCONNECT       // out = bool*
};
