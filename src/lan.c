#include "lan.h"

#ifdef _WIN32
#include <winsock2.h>
#include <iphlpapi.h>
#else
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <stdio.h>
#include <stdlib.h>

bool lan_is_private(uint32_t address)
{
    return (address >> 24) == 10 || (address >> 20) == 0xac1 ||
           (address >> 16) == 0xc0a8 || (address >> 16) == 0xa9fe;
}

static void visit_address(const struct sockaddr_in *socket_address, uint32_t mask,
                          lan_address_fn callback, void *data)
{
    uint32_t address = ntohl(socket_address->sin_addr.s_addr);
    if (!mask || !lan_is_private(address))
        return;
    char text[16];
    snprintf(text, sizeof text, "%u.%u.%u.%u", (unsigned)(address >> 24),
             (unsigned)(address >> 16 & 255), (unsigned)(address >> 8 & 255), (unsigned)(address & 255));
    callback(text, address, mask, data);
}

#ifdef _WIN32
void lan_foreach_address(lan_address_fn callback, void *data)
{
    ULONG bytes = 15000, status = ERROR_BUFFER_OVERFLOW;
    IP_ADAPTER_ADDRESSES *adapters = NULL;
    for (int attempt = 0; attempt < 3 && status == ERROR_BUFFER_OVERFLOW; ++attempt) {
        void *buffer = realloc(adapters, bytes);
        if (!buffer)
            break;
        adapters = buffer;
        status = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                       GAA_FLAG_SKIP_DNS_SERVER, NULL, adapters, &bytes);
    }
    for (IP_ADAPTER_ADDRESSES *adapter = status == NO_ERROR ? adapters : NULL; adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
            continue;
        for (IP_ADAPTER_UNICAST_ADDRESS *entry = adapter->FirstUnicastAddress; entry; entry = entry->Next) {
            const struct sockaddr *address = entry->Address.lpSockaddr;
            unsigned prefix = entry->OnLinkPrefixLength;
            if (address && address->sa_family == AF_INET && prefix > 0 && prefix <= 32)
                visit_address((const struct sockaddr_in *)address, UINT32_MAX << (32 - prefix), callback, data);
        }
    }
    free(adapters);
}
#else
void lan_foreach_address(lan_address_fn callback, void *data)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return;
    struct ifreq *entries = NULL;
    for (size_t count = 16; count <= 4096; count *= 2) {
        void *buffer = realloc(entries, count * sizeof *entries);
        if (!buffer)
            break;
        entries = buffer;
        int bytes = (int)(count * sizeof *entries);
        struct ifconf interfaces = {.ifc_len = bytes, .ifc_req = entries};
        if (ioctl(fd, SIOCGIFCONF, &interfaces) < 0)
            break;
        if (interfaces.ifc_len == bytes)
            continue;
        for (size_t i = 0; i < (size_t)interfaces.ifc_len / sizeof *entries; ++i) {
            struct ifreq attributes = entries[i];
            if (entries[i].ifr_addr.sa_family != AF_INET || ioctl(fd, SIOCGIFFLAGS, &attributes) < 0 ||
                !(attributes.ifr_flags & IFF_UP) || ioctl(fd, SIOCGIFNETMASK, &attributes) < 0)
                continue;
            const struct sockaddr_in *mask = (const struct sockaddr_in *)&attributes.ifr_netmask;
            visit_address((const struct sockaddr_in *)&entries[i].ifr_addr, ntohl(mask->sin_addr.s_addr), callback, data);
        }
        break;
    }
    free(entries);
    close(fd);
}
#endif
