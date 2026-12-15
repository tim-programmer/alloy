#include "Platform.h"
#include <cstdio>
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
// Winsock 2 has to come before the rest of the Windows headers.
#include <winsock2.h>
#include <ws2tcpip.h>

#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace alloy::platform {
namespace {
#ifdef _WIN32
using Native = SOCKET;
using Length = int;
constexpr int sendFlags = 0;
bool started() {
  static bool ready = [] {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  return ready;
}
Native open() {
  return started() ? ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)
                   : INVALID_SOCKET;
}
bool valid(Native socket) { return socket != INVALID_SOCKET; }
void close(Native socket) { closesocket(socket); }
#else
using Native = int;
using Length = socklen_t;
#ifdef MSG_NOSIGNAL
constexpr int sendFlags = MSG_NOSIGNAL;
#else
constexpr int sendFlags = 0;
#endif
Native open() {
  Native socket = ::socket(AF_INET, SOCK_STREAM, 0);
  // Programs that alloyc starts must not keep the connection.
  if (socket >= 0)
    fcntl(socket, F_SETFD, FD_CLOEXEC);
  return socket;
}
bool valid(Native socket) { return socket >= 0; }
void close(Native socket) { ::close(socket); }
#endif
Native native(Socket socket) { return static_cast<Native>(socket); }
sockaddr_in loopback(unsigned port) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return address;
}
} // namespace

unsigned freeLoopbackPort() {
  Native probe = open();
  if (!valid(probe))
    return 0;
  auto address = loopback(0);
  Length size = sizeof(address);
  bool good =
      !bind(probe, reinterpret_cast<sockaddr *>(&address), size) &&
      !getsockname(probe, reinterpret_cast<sockaddr *>(&address), &size);
  close(probe);
  return good ? ntohs(address.sin_port) : 0;
}

Socket connectLoopback(unsigned port) {
  Native socket = open();
  if (!valid(socket))
    return noSocket;
  auto address = loopback(port);
  if (::connect(socket, reinterpret_cast<sockaddr *>(&address),
                sizeof(address))) {
    close(socket);
    return noSocket;
  }
  int on = 1;
  setsockopt(socket, IPPROTO_TCP, TCP_NODELAY,
             reinterpret_cast<const char *>(&on), sizeof(on));
  return static_cast<Socket>(socket);
}

void closeSocket(Socket socket) {
  if (socket != noSocket)
    close(native(socket));
}

long sendBytes(Socket socket, const char *bytes, size_t size) {
  return ::send(native(socket), bytes, static_cast<int>(size), sendFlags);
}

long receiveBytes(Socket socket, char *bytes, size_t size) {
  return ::recv(native(socket), bytes, static_cast<int>(size), 0);
}

bool readable(Socket socket, int milliseconds) {
#ifdef _WIN32
  WSAPOLLFD waiting{native(socket), POLLRDNORM, 0};
  return WSAPoll(&waiting, 1, milliseconds) > 0;
#else
  pollfd waiting{native(socket), POLLIN, 0};
  return poll(&waiting, 1, milliseconds) > 0;
#endif
}

void stopProgram(const llvm::sys::ProcessInfo &program, bool force) {
#ifdef _WIN32
  // Windows has no signal that asks a console program to end.
  (void)force;
  TerminateProcess(program.Process, 1);
#else
  kill(program.Pid, force ? SIGKILL : SIGTERM);
#endif
}

void binaryStandardStreams() {
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#endif
}

long readInput(char *bytes, size_t size) {
#ifdef _WIN32
  return _read(0, bytes, static_cast<unsigned>(size));
#else
  long n;
  do
    n = ::read(STDIN_FILENO, bytes, size);
  while (n < 0 && errno == EINTR);
  return n;
#endif
}

bool inputWaiting() {
#ifdef _WIN32
  DWORD available = 0;
  return PeekNamedPipe(GetStdHandle(STD_INPUT_HANDLE), nullptr, 0, nullptr,
                       &available, nullptr) &&
         available > 0;
#else
  pollfd in{STDIN_FILENO, POLLIN, 0};
  return poll(&in, 1, 0) > 0;
#endif
}
} // namespace alloy::platform
