// SRV records: a player types a domain without a port, and the domain's record says which machine and port the server is on.
//   _opentruck._udp.example.com.  300  IN  SRV  0 5 42871 play.example.com.
// An IP, or an address with a port, is never looked up. No record, or a failed lookup: the domain itself on the default port.
#pragma once
#include <stdint.h>
#include <memory>
#include <string>

namespace srv {

constexpr int MAX_TARGETS = 8, MAX_HOST = 128;
struct target {
    uint16_t priority, weight, port;
    char host[MAX_HOST];
};
struct answer {
    int count;
    target targets[MAX_TARGETS];  // in the order to try them
};

std::string address(const char *host, uint16_t port);  // to show and to save. port 0 = none given: only the domain, 42870 for an IP
bool wanted(const char *host);                  // a domain, not an IP or a name in the LAN
bool host_from_dns(const wchar_t *name, char *out);  // false = not a usable host name ("." = the domain has no server)
void sort(answer *found, uint32_t (*random)());  // lowest priority first, weight picks between equal ones (RFC 2782)
bool find(const char *host, answer *out);       // waits for DNS: worker threads only. false = no record
bool find_record(const char *record, answer *out);  // the same with the full name, for the test

// The same without waiting, for the game thread. Dropping it early is fine: the thread finishes by itself, and keeps the DLL loaded until then.
class lookup {
public:
    bool start(const char *host);
    void cancel() { shared_.reset(); }
    bool running() const { return shared_ != nullptr; }
    bool poll(answer *out);  // true once, when it's done. out->count 0 = no record
    struct state;
private:
    std::shared_ptr<state> shared_;
};

}  // namespace srv
