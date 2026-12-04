// What `deckmux serve` captures from.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "shm.h"

namespace deckmux {

struct InputConfig {
    std::string device;        // display name, index, or "test"
    std::string name;          // of the virtual input; derived from the device if empty
    std::string mode;          // "auto", or a mode such as 1080i50
    std::string connection;    // sdi, hdmi, ...; empty keeps the card's setting
    bool tenBit = true;
    uint32_t copies = 1;
};

// Publishes frames from construction to destruction. Constructors throw
// std::runtime_error when the source is unavailable.
class Source {
public:
    virtual ~Source() = default;
    // Called a few times per second. Throws when the source has failed and
    // needs to be opened again.
    virtual void check() = 0;
};

std::unique_ptr<Source> openCard(const InputConfig& config, const std::string& ringPath);
std::unique_ptr<Source> openTestSource(const InputConfig& config, const std::string& ringPath);

// Finds "1080p25" as well as "1080 P25" and the SDK's four-character codes.
const ModeInfo* findMode(const std::vector<ModeInfo>& modes, const std::string& name);

struct CardInfo {
    std::string name, model;
    bool capture = false;
    std::string connections;
};
std::vector<CardInfo> listCards();

void log(const std::string& message);

}  // namespace deckmux
