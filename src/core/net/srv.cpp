#define _CRT_RAND_S
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windns.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <new>
#include <utility>

#include "srv.h"
#include "shared/otp.h"

#pragma comment(lib, "dnsapi.lib")

namespace srv {

std::string address(const char *host, uint16_t port) {
    if (!port && wanted(host)) return host;
    return std::string(host) + ":" + std::to_string(port ? port : otp::DEFAULT_PORT);
}

bool wanted(const char *host) {
    in_addr ip;
    size_t len = strlen(host);
    return len && len < MAX_HOST && strchr(host, '.') && host[0] != '.' && inet_pton(AF_INET, host, &ip) != 1;
}

bool host_from_dns(const wchar_t *name, char *out) {
    out[0] = 0;
    size_t len = name ? wcsnlen(name, MAX_HOST) : 0;
    if (len && len < MAX_HOST && name[len - 1] == L'.') len--;
    if (!len || len >= MAX_HOST) return false;
    for (size_t i = 0; i < len; i++) {
        wchar_t c = name[i];
        bool letter = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9');
        if (!letter && c != L'.' && c != L'-' && c != L'_') {
            out[0] = 0;
            return false;
        }
        out[i] = (char)c;
    }
    out[len] = 0;
    return true;
}

void sort(answer *found, uint32_t (*random)()) {
    for (int i = 0; i < found->count; i++) {
        uint16_t lowest = 0xFFFF;
        for (int k = i; k < found->count; k++)
            if (found->targets[k].priority < lowest) lowest = found->targets[k].priority;
        uint32_t total = 0;
        for (int k = i; k < found->count; k++)
            if (found->targets[k].priority == lowest) total += found->targets[k].weight;
        uint32_t wanted_sum = total ? random() % total : 0, sum = 0;
        int pick = -1;
        for (int k = i; k < found->count; k++) {
            if (found->targets[k].priority != lowest) continue;
            sum += found->targets[k].weight;
            if (!total || sum > wanted_sum) {
                pick = k;
                break;
            }
        }
        if (pick != i) std::swap(found->targets[i], found->targets[pick]);
    }
}

static uint32_t random_u32() {
    unsigned value = 0;
    rand_s(&value);
    return value;
}

#ifdef OT_SRV_TEST  // test/secure_client: the records are in a file, "priority port host" per line
bool find_record(const char *, answer *out) {
    *out = {};
    FILE *in = fopen(getenv("SRV_RECORDS") ? getenv("SRV_RECORDS") : "", "r");
    if (!in) return false;
    for (unsigned priority, port; out->count < MAX_TARGETS && fscanf(in, "%u %u %127s", &priority, &port, out->targets[out->count].host) == 3; out->count++) {
        out->targets[out->count].priority = (uint16_t)priority;
        out->targets[out->count].port = (uint16_t)port;
    }
    fclose(in);
    sort(out, random_u32);
    return out->count > 0;
}
#else
bool find_record(const char *record, answer *out) {
    *out = {};
    wchar_t name[256];
    if (!MultiByteToWideChar(CP_UTF8, 0, record, -1, name, 256)) return false;
    PDNS_RECORDW records = nullptr;
    if (DnsQuery_W(name, DNS_TYPE_SRV, DNS_QUERY_STANDARD, nullptr, (PDNS_RECORD *)&records, nullptr)) return false;
    for (PDNS_RECORDW r = records; r && out->count < MAX_TARGETS; r = r->pNext) {
        if (r->wType != DNS_TYPE_SRV || r->Flags.S.Section != DnsSectionAnswer) continue;
        target &to = out->targets[out->count];
        if (!r->Data.SRV.wPort || !host_from_dns(r->Data.SRV.pNameTarget, to.host)) continue;
        to.priority = r->Data.SRV.wPriority;
        to.weight = r->Data.SRV.wWeight;
        to.port = r->Data.SRV.wPort;
        out->count++;
    }
    if (records) DnsRecordListFree((PDNS_RECORD)records, DnsFreeRecordList);
    sort(out, random_u32);
    return out->count > 0;
}
#endif

bool find(const char *host, answer *out) {
    *out = {};
    char record[256];
    if (!wanted(host)) return false;
    snprintf(record, sizeof record, "_opentruck._udp.%s", host);
    return find_record(record, out);
}

struct lookup::state {
    char host[MAX_HOST];
    HMODULE module;
    answer found;
    std::atomic<bool> done;
};

static DWORD WINAPI lookup_thread(void *arg) {
    auto *held = (std::shared_ptr<lookup::state> *)arg;
    HMODULE module = (*held)->module;
    find((*held)->host, &(*held)->found);
    (*held)->done = true;
    delete held;
    FreeLibraryAndExitThread(module, 0);
}

bool lookup::start(const char *host) {
    cancel();
    if (!wanted(host)) return false;
    auto made = std::make_shared<state>();
    snprintf(made->host, sizeof made->host, "%s", host);
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&lookup_thread, &made->module)) return false;
    auto *held = new std::shared_ptr<state>(made);
    HANDLE thread = CreateThread(nullptr, 0, lookup_thread, held, 0, nullptr);
    if (!thread) {
        FreeLibrary(made->module);
        delete held;
        return false;
    }
    CloseHandle(thread);
    shared_ = made;
    return true;
}

bool lookup::poll(answer *out) {
    if (!shared_ || !shared_->done) return false;
    *out = shared_->found;
    shared_.reset();
    return true;
}

}  // namespace srv
