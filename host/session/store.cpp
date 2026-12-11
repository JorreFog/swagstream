#include "store.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <ctime>
#include <fstream>
#include <sstream>

#include "swag/crypto.h"

namespace swag::host {

std::string default_config_dir() {
    const char* x = std::getenv("XDG_CONFIG_HOME");
    std::string base = x && *x ? x : std::string(std::getenv("HOME") ? std::getenv("HOME") : ".") + "/.config";
    return base + "/swagstream";
}

PairingStore::PairingStore(std::string dir) : dir_(dir.empty() ? default_config_dir() : std::move(dir)) {}

static bool write_private(const std::string& path, const std::string& content, std::string* err) {
    std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) {
            if (err) *err = "cannot write " + tmp;
            return false;
        }
        f << content;
    }
    chmod(tmp.c_str(), 0600);
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        if (err) *err = "cannot rename " + tmp;
        return false;
    }
    return true;
}

bool PairingStore::load(std::string* err) {
    mkdir(dir_.c_str(), 0700);
    std::string hp = dir_ + "/host";
    std::ifstream h(hp);
    std::string line;
    bool have_id = false;
    while (std::getline(h, line)) {
        if (line.rfind("host_id ", 0) == 0) have_id = from_hex(line.substr(8), host_id_.data(), 16);
        if (line.rfind("name ", 0) == 0) host_name_ = line.substr(5);
    }
    if (!have_id) {
        random_bytes(host_id_.data(), 16);
        char hn[256] = {0};
        gethostname(hn, sizeof hn - 1);
        host_name_ = hn[0] ? hn : "swagstream-host";
        if (!write_private(hp, "host_id " + to_hex(host_id_.data(), 16) + "\nname " + host_name_ + "\n", err))
            return false;
    }
    std::ifstream c(dir_ + "/clients");
    while (std::getline(c, line)) {
        // client <id hex> <key hex> <date> <name...>
        std::istringstream is(line);
        std::string tag, id, key, date;
        if (!(is >> tag >> id >> key >> date) || tag != "client") continue;
        std::string name;
        std::getline(is, name);
        if (!name.empty() && name[0] == ' ') name.erase(0, 1);
        PairedClient pc;
        if (!from_hex(id, pc.client_id.data(), 16) || !from_hex(key, pc.pair_key.data(), 32)) continue;
        pc.name = name;
        pc.paired_at = date;
        clients_[id] = pc;
    }
    return true;
}

bool PairingStore::save_clients(std::string* err) const {
    std::ostringstream os;
    os << "# swagstream paired clients: client <id> <pair key> <date> <name>. Delete a line to unpair.\n";
    for (auto& [id, c] : clients_)
        os << "client " << id << " " << to_hex(c.pair_key.data(), 32) << " " << c.paired_at << " " << c.name << "\n";
    return write_private(dir_ + "/clients", os.str(), err);
}

std::optional<PairedClient> PairingStore::find(const Id16& client_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = clients_.find(to_hex(client_id.data(), 16));
    if (it == clients_.end()) return std::nullopt;
    return it->second;
}

bool PairingStore::add(const PairedClient& c, std::string* err) {
    std::lock_guard<std::mutex> lk(mu_);
    PairedClient pc = c;
    if (pc.paired_at.empty()) {
        char buf[32];
        time_t t = time(nullptr);
        strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M", localtime(&t));
        pc.paired_at = buf;
    }
    for (auto& ch : pc.name)
        if (ch == '\n' || ch == '\r') ch = ' ';
    clients_[to_hex(c.client_id.data(), 16)] = pc;
    return save_clients(err);
}

bool PairingStore::remove(const Id16& client_id) {
    std::lock_guard<std::mutex> lk(mu_);
    bool r = clients_.erase(to_hex(client_id.data(), 16)) > 0;
    save_clients(nullptr);
    return r;
}

std::map<std::string, PairedClient> PairingStore::all() const {
    std::lock_guard<std::mutex> lk(mu_);
    return clients_;
}

}  // namespace swag::host
