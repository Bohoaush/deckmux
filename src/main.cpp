// The deckmux command.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <stdexcept>
#include <sys/file.h>
#include <thread>
#include <unistd.h>

#include "source.h"

using namespace deckmux;

namespace {

constexpr const char* kUsage =
    "Share DeckLink inputs between applications.\n"
    "\n"
    "  deckmux devices                 list the DeckLink devices in this computer\n"
    "  deckmux serve [-c FILE]         share the inputs listed in the configuration file\n"
    "  deckmux serve DEVICE...         share these devices (by name or number; 'test' = colour bars)\n"
    "  deckmux status                  show the virtual inputs\n"
    "  deckmux run COMMAND [ARG...]    start an application that sees the virtual inputs\n"
    "\n"
    "The configuration file defaults to ~/.config/deckmux.conf, then /etc/deckmux.conf.\n";

std::string trim(const std::string& text) {
    size_t begin = text.find_first_not_of(" \t\r"), end = text.find_last_not_of(" \t\r");
    return begin == std::string::npos ? "" : text.substr(begin, end - begin + 1);
}

// ---- configuration

InputConfig defaultConfig(const std::string& device) {
    InputConfig config;
    config.device = device;
    config.mode = "auto";
    return config;
}

void setOption(InputConfig& config, const std::string& key, const std::string& value) {
    if (key == "device") config.device = value;
    else if (key == "name") config.name = value;
    else if (key == "mode") config.mode = value;
    else if (key == "connection") config.connection = value;
    else if (key == "bits" && (value == "8" || value == "10")) config.tenBit = value == "10";
    else if (key == "copies" && value.size() == 1 && value[0] >= '1' && value[0] <= '9') config.copies = value[0] - '0';
    else throw std::runtime_error("invalid setting '" + key + " = " + value + "'");
}

std::vector<InputConfig> readConfig(std::string path) {
    if (path.empty()) {
        const char* home = getenv("HOME");
        path = std::string(home ? home : "") + "/.config/deckmux.conf";
        if (access(path.c_str(), R_OK) != 0) path = "/etc/deckmux.conf";
    }
    std::ifstream file(path);
    if (!file) throw std::runtime_error("cannot read " + path + "; name the devices to share, or create it");
    std::vector<InputConfig> inputs;
    std::string line;
    for (int number = 1; std::getline(file, line); number++) {
        if (size_t comment = line.find(" #"); comment != std::string::npos) line.resize(comment);
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        std::string where = path + ":" + std::to_string(number) + ": ";
        if (line == "[input]") {
            inputs.push_back(defaultConfig(""));
            continue;
        }
        size_t equals = line.find('=');
        if (equals == std::string::npos || inputs.empty()) throw std::runtime_error(where + "expected [input] or key = value");
        try {
            setOption(inputs.back(), trim(line.substr(0, equals)), trim(line.substr(equals + 1)));
        } catch (const std::runtime_error& error) {
            throw std::runtime_error(where + error.what());
        }
    }
    for (const InputConfig& input : inputs)
        if (input.device.empty()) throw std::runtime_error(path + ": [input] without a device");
    if (inputs.empty()) throw std::runtime_error(path + ": no [input] sections");
    return inputs;
}

// ---- serve

std::atomic<bool> stopping{false};

void pauseFor(int milliseconds) {
    for (int waited = 0; waited < milliseconds && !stopping; waited += 100) usleep(100'000);
}

// Keeps one input running, through unplugged cards and other applications
// holding the device.
void serveInput(const InputConfig& config, const std::string& ringPath) {
    std::string lastError;
    while (!stopping) {
        try {
            auto source = config.device == "test" ? openTestSource(config, ringPath) : openCard(config, ringPath);
            lastError.clear();
            while (!stopping) {
                source->check();
                pauseFor(200);
            }
        } catch (const std::exception& error) {
            if (lastError != error.what()) log(config.device + ": " + error.what() + "; retrying");
            lastError = error.what();
            pauseFor(2000);
        }
    }
}

int serve(int count, char** arguments) {
    std::vector<InputConfig> inputs;
    std::string configPath, directory = ringDirectory();
    for (int i = 0; i < count; i++) {
        if (strcmp(arguments[i], "-c") == 0 && i + 1 < count) configPath = arguments[++i];
        else if (strcmp(arguments[i], "-d") == 0 && i + 1 < count) directory = arguments[++i];  // for tests
        else if (arguments[i][0] == '-') throw std::runtime_error(std::string("unknown option ") + arguments[i]);
        else inputs.push_back(defaultConfig(arguments[i]));
    }
    if (inputs.empty()) inputs = readConfig(configPath);

    int lock = open((directory + "/.deckmux.lock").c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
    if (lock < 0) throw std::runtime_error("cannot write to " + directory + ": " + strerror(errno));
    if (flock(lock, LOCK_EX | LOCK_NB) != 0) throw std::runtime_error("deckmux is already running");
    for (const std::string& stale : listRings(directory)) unlink(stale.c_str());

    // Written by 'make enable'.
    if (access("/etc/ld.so.conf.d/000-deckmux.conf", F_OK) != 0)
        log("Only applications started with 'deckmux run' see the virtual inputs; 'sudo make enable' changes that");

    std::signal(SIGINT, [](int) { stopping = true; });
    std::signal(SIGTERM, [](int) { stopping = true; });
    std::vector<std::thread> threads;
    for (size_t i = 0; i < inputs.size(); i++) {
        char name[32];
        snprintf(name, sizeof name, "/deckmux-%02zu", i);
        threads.emplace_back(serveInput, inputs[i], directory + name);
    }
    for (std::thread& thread : threads) thread.join();
    return 0;
}

// ---- other commands

int showDevices() {
    std::vector<CardInfo> cards = listCards();
    if (cards.empty()) printf("No DeckLink devices found.\n");
    for (size_t i = 0; i < cards.size(); i++)
        printf("%zu  %s  (%s)\n", i, cards[i].name.c_str(),
               cards[i].capture ? ("inputs: " + cards[i].connections).c_str() : "output only");
    return 0;
}

int showStatus() {
    bool any = false;
    for (const std::string& path : listRings(ringDirectory())) {
        Reader reader;
        if (!reader.open(path)) continue;
        any = true;
        const Header& header = reader.header();
        std::string signal = "no signal";
        for (uint32_t i = 0; i < header.modeCount; i++)
            if (header.signalLocked && header.modes[i].id == header.currentMode) signal = header.modes[i].name;
        printf("%s%s: %s, %llu frames\n", header.name,
               header.copies > 1 ? (" 1-" + std::to_string(header.copies)).c_str() : "", signal.c_str(),
               static_cast<unsigned long long>(reader.head()));
    }
    if (!any) printf("No virtual inputs; is 'deckmux serve' running?\n");
    return any ? 0 : 1;
}

int runCommand(int count, char** arguments) {
    if (count == 0) throw std::runtime_error("run needs a command");
    char executable[PATH_MAX] = {};
    if (readlink("/proc/self/exe", executable, sizeof executable - 1) < 0) throw std::runtime_error("cannot find myself");
    std::string here(executable);
    here.resize(here.rfind('/'));
    std::string libraries;
    for (const std::string& candidate : {here, here + "/../lib/deckmux"})
        if (libraries.empty() && access((candidate + "/libDeckLinkAPI.so").c_str(), R_OK) == 0) libraries = candidate;
    if (libraries.empty()) throw std::runtime_error("cannot find deckmux's libDeckLinkAPI.so");
    if (const char* inherited = getenv("LD_LIBRARY_PATH"); inherited && *inherited) libraries += std::string(":") + inherited;
    setenv("LD_LIBRARY_PATH", libraries.c_str(), 1);
    execvp(arguments[0], arguments);
    throw std::runtime_error(std::string("cannot run ") + arguments[0] + ": " + strerror(errno));
}

}  // namespace

void deckmux::log(const std::string& message) { fprintf(stderr, "%s\n", message.c_str()); }

const ModeInfo* deckmux::findMode(const std::vector<ModeInfo>& modes, const std::string& name) {
    auto normalize = [](const std::string& text) {
        std::string result;
        for (unsigned char c : text)
            if (!isspace(c)) result += tolower(c);
        return result;
    };
    for (const ModeInfo& mode : modes) {
        char code[5] = {char(mode.id >> 24), char(mode.id >> 16), char(mode.id >> 8), char(mode.id), 0};
        if (name == code || normalize(name) == normalize(mode.name)) return &mode;
    }
    return nullptr;
}

int main(int argc, char** argv) {
    std::string command = argc > 1 ? argv[1] : "";
    try {
        if (command == "devices") return showDevices();
        if (command == "serve") return serve(argc - 2, argv + 2);
        if (command == "status") return showStatus();
        if (command == "run") return runCommand(argc - 2, argv + 2);
    } catch (const std::exception& error) {
        fprintf(stderr, "deckmux: %s\n", error.what());
        return 1;
    }
    bool help = command == "help" || command == "--help" || command == "-h";
    fputs(kUsage, help ? stdout : stderr);
    return help ? 0 : 2;
}
