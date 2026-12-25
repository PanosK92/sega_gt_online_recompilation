#pragma once
#ifdef _WIN32
#include <winsock2.h>
using XboxSocketHandle = SOCKET;
constexpr XboxSocketHandle k_invalid_xbox_socket = INVALID_SOCKET;
#else
#include <netinet/in.h>
using XboxSocketHandle = int;
constexpr XboxSocketHandle k_invalid_xbox_socket = -1;
#endif
#include <cstdint>
#include <string>
#include <array>
#include <vector>

struct Cpu;
class XboxVirtualMemory;

class XboxEthernet
{
    XboxSocketHandle socket = k_invalid_xbox_socket;
    struct Console
    {
        std::array<char, 6> mac;
        sockaddr_in endpoint;
    };
    std::vector<sockaddr_in> peers;
    std::vector<bool> fixed_port; // Parallel to peers: the player named this port.
    std::vector<Console> consoles; // Found by discovery.
    std::vector<in_addr> broadcasts;
    uint64_t next_adapter_scan = 0;
    uint16_t discovery_port = 0;
    bool discover = false;
    std::array<char, 6> local_mac{};
    bool have_local_mac = false;
    bool loopback_only = false;
    std::string unavailable;
    uint32_t tx = 0, rx = 0;
    uint64_t next_receive = 0;
    void startup_failed(const std::string& error);
    bool broadcast_frame(const char* frame, uint32_t size, uint64_t now);
    bool accept_frame(const char* frame, const sockaddr_in& sender);
    int receive_datagram(char* frame, int capacity, sockaddr_in& sender);
    void transmit(Cpu& cpu, const XboxVirtualMemory& memory, uint64_t now);
    void receive(Cpu& cpu, const XboxVirtualMemory& memory);
public:
    explicit XboxEthernet(const std::string& peer_address);
    ~XboxEthernet();
    uint32_t link_state() const { return socket == k_invalid_xbox_socket ? 0 : 1 | 2 | 8; }
    bool local_test_network() const { return loopback_only && socket != k_invalid_xbox_socket; }
    // Why auto could not open the network. Empty when it is fine.
    const std::string& startup_error() const { return unavailable; }
    bool service(Cpu& cpu, const XboxVirtualMemory& memory, uint64_t now);
};
