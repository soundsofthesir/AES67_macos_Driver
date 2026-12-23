// Linux stand-in for <net/if_dl.h>, for the portable test build only. Both
// systems list an interface's hardware address in getifaddrs(), under
// different names.
#pragma once
#include <netpacket/packet.h>
#include <sys/socket.h>

#define AF_LINK AF_PACKET
#define sockaddr_dl sockaddr_ll
#define sdl_alen sll_halen
#define LLADDR(link) ((link)->sll_addr)
