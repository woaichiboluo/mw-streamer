#ifndef MW_STREAMER_TESTS_PLATFORM_LOOPBACK_PORT_H_
#define MW_STREAMER_TESTS_PLATFORM_LOOPBACK_PORT_H_

#if defined(_WIN32)
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <cstdint>

namespace mw::streamer::test {

inline std::uint16_t ReservePort() {
#if defined(_WIN32)
  WSADATA data;
  REQUIRE(WSAStartup(MAKEWORD(2, 2), &data) == 0);
#endif
  struct Socket final {
#if defined(_WIN32)
    SOCKET handle = INVALID_SOCKET;
    ~Socket() {
      closesocket(handle);
      WSACleanup();
    }
#else
    int handle = -1;
    ~Socket() { close(handle); }
#endif
  };
  Socket socket;
  socket.handle = ::socket(AF_INET, SOCK_STREAM, 0);
#if defined(_WIN32)
  REQUIRE(socket.handle != INVALID_SOCKET);
#else
  REQUIRE(socket.handle >= 0);
#endif
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(bind(socket.handle, reinterpret_cast<sockaddr*>(&address),
               sizeof(address)) == 0);
#if defined(_WIN32)
  int size = sizeof(address);
#else
  socklen_t size = sizeof(address);
#endif
  REQUIRE(getsockname(socket.handle, reinterpret_cast<sockaddr*>(&address),
                      &size) == 0);
  return ntohs(address.sin_port);
}

}  // namespace mw::streamer::test

#endif  // MW_STREAMER_TESTS_PLATFORM_LOOPBACK_PORT_H_
