// Steam virtual LAN (fase 6, milestone B): definitions shared by the injected DLL (net.cpp, steamnet.cpp)
// and the helper process r6v2net.exe. Own code, MIT licence.
//
// The game process runs as Steam app 15120 (its Steam wrapper). Steam networking runs in a separate
// helper, r6v2net.exe, as app 480 (Spacewar). DLL and helper talk over a local named pipe in message
// mode (one WriteFile = one frame): \\.\pipe\r6v2net-<game pid>.
#pragma once
#include <cstdint>

namespace r6v2 {
namespace vnet {

// Virtual LAN protocol version. Goes into the lobby data ("proto") and into every Steam message;
// raise it on any change of the Steam message format or the virtual address scheme.
constexpr uint32_t kProto = 1;
constexpr const char* kGameKey = "rainbow-six-vegas-2"; // lobby data "game" (app 480 is shared by many games)

// Virtual subnet 10.73.0.0/16 (host byte order). The lobby owner hands out 10.73.0.<slot>.
constexpr uint32_t kNet = 0x0A490000;
constexpr uint32_t kMask = 0xFFFF0000;
constexpr uint32_t kBcast = kNet | ~kMask; // 10.73.255.255
inline bool IsVirtual(uint32_t hostOrderIp) { return (hostOrderIp & kMask) == kNet; }

constexpr int kMaxFrame = 65536;

// Pipe frames: 1 byte type + body. Addresses in network byte order, ports in host byte order.
enum : uint8_t {
    F_HELLO = 1,   // DLL -> helper: text "proto=1\nmodver=...\npid=..."
    F_UDP_OUT = 2, // DLL -> helper: UdpHdr (ip = destination) + payload
    F_UDP_IN = 3,  // helper -> DLL: UdpHdr (ip = source) + payload
    F_STATE = 4,   // helper -> DLL: text, "key=value" lines (status for the UI, own virtual IP)
    F_CMD = 5,     // DLL -> helper: text command from the UI ("host public", "join 3", ...)
};

#pragma pack(push, 1)
struct UdpHdr {
    uint16_t srcPort;
    uint16_t dstPort;
    uint32_t ip;      // DLL->helper: destination (unicast vIP, 10.73.255.255 or 255.255.255.255); helper->DLL: source vIP
    uint32_t dstIp;   // helper->DLL: destination the sender used (own vIP or broadcast); DLL->helper: 0
};
#pragma pack(pop)

} // namespace vnet
} // namespace r6v2
