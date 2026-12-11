// Host identity and paired clients, stored in $XDG_CONFIG_HOME/swagstream (default ~/.config/swagstream), mode 0600.
#pragma once
#include <map>
#include <mutex>
#include <optional>
#include <string>

#include "swag/protocol.h"

namespace swag::host {

struct PairedClient {
    Id16 client_id{};
    std::string name;
    Key32 pair_key{};
    std::string paired_at;
};

class PairingStore {
public:
    explicit PairingStore(std::string dir = "");
    bool load(std::string* err);
    const Id16& host_id() const { return host_id_; }
    const std::string& host_name() const { return host_name_; }
    std::optional<PairedClient> find(const Id16& client_id) const;
    bool add(const PairedClient& c, std::string* err);
    bool remove(const Id16& client_id);
    std::map<std::string, PairedClient> all() const;
    const std::string& dir() const { return dir_; }

private:
    bool save_clients(std::string* err) const;
    std::string dir_;
    Id16 host_id_{};
    std::string host_name_;
    mutable std::mutex mu_;
    std::map<std::string, PairedClient> clients_;  // key = hex client id
};

std::string default_config_dir();

}  // namespace swag::host
