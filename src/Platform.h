// What Linux, macOS and Windows do differently, kept here so that no other file
// includes the headers of the system.
#pragma once
#include <cstddef>
#include <cstdint>
#include <llvm/Support/Program.h>
#include <string>
#include <vector>

namespace alloy::platform {
// A connection over TCP, or none.
using Socket = intptr_t;
constexpr Socket noSocket = -1;

// A port on 127.0.0.1 that nothing listens on, or zero.
unsigned freeLoopbackPort();
// A connection to 127.0.0.1 that sends small packets at once.
Socket connectLoopback(unsigned port);
void closeSocket(Socket socket);
// Like send and recv. Fewer than one byte means the connection is lost.
long sendBytes(Socket socket, const char *bytes, size_t size);
long receiveBytes(Socket socket, char *bytes, size_t size);
// Whether bytes arrive within the time.
bool readable(Socket socket, int milliseconds);

// Asks a program to end, or ends it at once with `force`.
// Windows needs cmd.exe to run a .cmd or .bat file. Changes the program and its
// arguments to that.
void runnable(std::string &tool, std::vector<std::string> &command);
void stopProgram(const llvm::sys::ProcessInfo &program, bool force);

// Standard input and output without any translation of line ends.
void binaryStandardStreams();
// Bytes from standard input. Zero at its end, negative after an error.
long readInput(char *bytes, size_t size);
// Whether standard input has bytes that can be read without waiting.
bool inputWaiting();
} // namespace alloy::platform
