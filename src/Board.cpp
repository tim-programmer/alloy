// Runs tests on a development board. Every test is an image of its own, which
// the LinkServer debug server loads into RAM. Nothing is written to flash.
#include "Frontend.h"
#include <arpa/inet.h>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace alloy {
using namespace llvm;
namespace {
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

constexpr const char *layout = R"(ENTRY(Reset_Handler)
/* Secure SRAM banks A to G of the MCXN947. Bank H is off after a reset. */
MEMORY { SRAM (rwx) : ORIGIN = 0x30000000, LENGTH = 384K }
__stack_top = ORIGIN(SRAM) + LENGTH(SRAM);
SECTIONS {
    .vectors : { KEEP(*(.vectors)) } > SRAM
    .text : { *(.text*) *(.rodata*) } > SRAM
    .ARM.exidx : { *(.ARM.exidx*) } > SRAM
    .data : { *(.data*) } > SRAM
    .bss (NOLOAD) : ALIGN(4) {
        __bss_start = .;
        *(.bss*) *(COMMON)
        . = ALIGN(8);
        __bss_end = .;
    } > SRAM
    ASSERT(__bss_end <= __stack_top - 16384, "insufficient stack space")
}
)";
// Stops with `magic` in r4, an outcome in r0 and its details in r1 to r3.
constexpr const char *startup = R"(.syntax unified
.cpu cortex-m33
.thumb
.section .vectors,"a",%progbits
__vectors:
.word __stack_top
.word Reset_Handler
// C can define these two. An RTOS switches tasks in them.
.weak SVC_Handler
.thumb_set SVC_Handler, Default_Handler
.weak PendSV_Handler
.thumb_set PendSV_Handler, Default_Handler
.rept 9
.word Default_Handler
.endr
.word SVC_Handler, Default_Handler, Default_Handler, PendSV_Handler
// Each #interrupt(n) defines a strong alloy.handler.n.
.altmacro
.macro handler_slot n
.weak alloy.handler.\n
.thumb_set alloy.handler.\n, Default_Handler
.word alloy.handler.\n
.endm
.set slot, 15
.rept 157
handler_slot %slot
.set slot, slot + 1
.endr
.noaltmacro

.section .text.Reset_Handler,"ax",%progbits
.global Reset_Handler
.thumb_func
Reset_Handler:
    cpsid i
    movs r2, #0
    msr control, r2
    msr msplim, r2
    isb
    ldr r0, =__stack_top
    msr msp, r0
    msr faultmask, r2
    msr basepri, r2
    ldr r0, =0xe000ed08
    ldr r1, =__vectors
    str r1, [r0]
    // Full access to the FPU, which --float-abi=hard uses.
    ldr r0, =0xe000ed88
    ldr r1, [r0]
    orr r1, r1, #0xf00000
    str r1, [r0]
    dsb
    isb
    ldr r0, =__bss_start
    ldr r1, =__bss_end
    // A stack that grows into static data faults instead.
    msr msplim, r1
1:
    cmp r0, r1
    bhs 2f
    str r2, [r0], #4
    b 1b
2:
    bl main
// Lets a task pass the test, whose own code never gets to its end.
.global pass_test
.thumb_func
pass_test:
    movs r0, #1
    b stop

.global alloy_test_failed
.thumb_func
alloy_test_failed:
    mov r1, r0
    movs r0, #2
    b stop

.thumb_func
Default_Handler:
    cpsid i
    mrs r1, ipsr
    ldr r0, =0xe000ed28
    ldr r3, [r0]
    movs r2, #0
    // After a stack overflow there is no saved state to read.
    tst r3, #0x00100000
    bne 3f
    tst lr, #4
    ite eq
    mrseq r2, msp
    mrsne r2, psp
    ldr r2, [r2, #24]
3:
    movs r0, #3
    ldr r12, =__stack_top
    movs r4, #0
    msr msplim, r4
    msr msp, r12
stop:
    ldr r4, =0x414c4c59
    bkpt #0
    b stop

.global enable_interrupts
.thumb_func
enable_interrupts:
    dsb
    cpsie i
    isb
    bx lr

.global wait_interrupt
.thumb_func
wait_interrupt:
    wfi
    bx lr

.global dma_address
.thumb_func
dma_address:
    bx lr

.global memory_barrier
.thumb_func
memory_barrier:
    dsb
    bx lr
)";
constexpr uint32_t magic = 0x414c4c59;

struct Error {
  std::string message;
};

// A debug session in the remote protocol of GDB.
class Session {
  sys::ProcessInfo server;
  int socket = -1;
  std::string input;
  SmallString<128> log;
  size_t chunk = 256;

  [[noreturn]] void fail(const Twine &message) {
    std::string text = message.str();
    if (auto output = MemoryBuffer::getFile(log)) {
      auto tail = (*output)->getBuffer().rtrim().take_back(1500);
      if (!tail.empty())
        text += "\nLinkServer said:\n" + tail.str();
    }
    throw Error{text};
  }
  bool running() {
    if (!server.Pid)
      return false;
    if (sys::Wait(server, 0, nullptr, nullptr, true).Pid == 0)
      return true;
    server.Pid = 0;
    return false;
  }
  static sockaddr_in local(unsigned port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
  }
  // The server cannot pick a free port itself.
  unsigned freePort() {
    int probe = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    auto address = local(0);
    socklen_t size = sizeof(address);
    bool good =
        probe >= 0 &&
        !bind(probe, reinterpret_cast<sockaddr *>(&address), size) &&
        !getsockname(probe, reinterpret_cast<sockaddr *>(&address), &size);
    if (probe >= 0)
      close(probe);
    if (!good)
      fail("cannot find a free port for LinkServer");
    return ntohs(address.sin_port);
  }
  bool connect(unsigned port) {
    socket = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    auto address = local(port);
    if (socket >= 0 &&
        !::connect(socket, reinterpret_cast<sockaddr *>(&address),
                   sizeof(address))) {
      // Acknowledgements and requests are small packets of their own.
      int on = 1;
      setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
      return true;
    }
    if (socket >= 0)
      close(socket);
    socket = -1;
    return false;
  }
  void send(StringRef bytes) {
    while (!bytes.empty()) {
      auto sent = ::send(socket, bytes.data(), bytes.size(), MSG_NOSIGNAL);
      if (sent <= 0)
        fail("lost the connection to the board");
      bytes = bytes.drop_front(sent);
    }
  }
  void sendPacket(const Twine &payload) {
    auto text = payload.str();
    uint8_t sum = 0;
    for (char c : text)
      sum += static_cast<uint8_t>(c);
    send("$" + text + "#" + utohexstr(sum, true, 2));
  }
  // The next packet, or nothing if none arrives in time.
  std::optional<std::string> receive(milliseconds limit) {
    auto end = Clock::now() + limit;
    for (;;) {
      auto start = input.find('$');
      auto stop = start == std::string::npos ? start : input.find('#', start);
      if (stop != std::string::npos && stop + 2 < input.size()) {
        auto raw = input.substr(start + 1, stop - start - 1);
        input.erase(0, stop + 3);
        send("+");
        std::string text;
        for (size_t i = 0; i < raw.size(); ++i)
          if (raw[i] == '}' && i + 1 < raw.size())
            text += raw[++i] ^ 0x20;
          else if (raw[i] == '*' && i + 1 < raw.size() && !text.empty())
            text.append(std::max(0, raw[++i] - 29), text.back());
          else
            text += raw[i];
        // Console output can arrive at any time while the program runs.
        if (text.size() > 1 && text[0] == 'O' && text != "OK")
          continue;
        return text;
      }
      auto left =
          std::chrono::duration_cast<milliseconds>(end - Clock::now()).count();
      pollfd waiting{socket, POLLIN, 0};
      if (left <= 0 || poll(&waiting, 1, static_cast<int>(left)) <= 0) {
        if (Clock::now() >= end)
          return {};
        continue;
      }
      char bytes[4096];
      auto size = recv(socket, bytes, sizeof(bytes), 0);
      if (size <= 0)
        fail("lost the connection to the board");
      input.append(bytes, size);
    }
  }
  std::string request(const Twine &payload) {
    sendPacket(payload);
    auto reply = receive(seconds(20));
    if (!reply)
      fail("the board does not answer");
    return *reply;
  }
  void order(const Twine &payload, const Twine &purpose) {
    if (request(payload) != "OK")
      fail("cannot " + purpose);
  }

public:
  Session() = default;
  Session(const Session &) = delete;
  // Separate from the constructor, so that a failure cleans up as well.
  void start(Text probe) {
    auto chosen = std::getenv("ALLOY_LINKSERVER");
    std::string tool = chosen ? chosen : "/opt/linkserver/LinkServer";
    if (!sys::fs::can_execute(tool))
      fail("cannot run " + tool +
           ", install NXP LinkServer or set ALLOY_LINKSERVER");
    if (auto ec = sys::fs::createTemporaryFile("alloy-board", "log", log))
      fail(ec.message());
    auto port = freePort();
    std::vector<std::string> command{
        tool,     "gdbserver",  "--update-mode", "none",
        "--core", "cm33_core0", "--gdb-port",    std::to_string(port)};
    if (!probe.empty())
      command.insert(command.end(), {"--probe", std::string(probe)});
    command.push_back("MCXN947:FRDM-MCXN947");
    std::vector<StringRef> args(command.begin(), command.end());
    std::optional<StringRef> redirects[] = {StringRef(), StringRef(log),
                                            StringRef(log)};
    std::string error;
    server = sys::ExecuteNoWait(tool, args, std::nullopt, redirects, 0, &error);
    if (!server.Pid)
      fail("cannot start LinkServer: " + error);
    auto end = Clock::now() + seconds(30);
    while (!connect(port)) {
      if (!running())
        fail("cannot connect to the board");
      if (Clock::now() > end)
        fail("LinkServer did not start in time");
      std::this_thread::sleep_for(milliseconds(50));
    }
    auto features = request("qSupported");
    StringRef size = StringRef(features).split("PacketSize=").second;
    size_t most;
    if (!size.split(';').first.getAsInteger(16, most) && most > 256)
      chunk = std::min<size_t>((most - 64) / 2, 4096) & ~size_t(7);
    request("?");
  }
  ~Session() {
    if (socket >= 0)
      close(socket);
    // Without a connection the server ends by itself.
    auto end = Clock::now() + seconds(socket >= 0 ? 5 : 0);
    while (running() && Clock::now() < end)
      std::this_thread::sleep_for(milliseconds(20));
    if (running()) {
      kill(server.Pid, SIGTERM);
      end = Clock::now() + seconds(2);
      while (running() && Clock::now() < end)
        std::this_thread::sleep_for(milliseconds(20));
      if (running())
        kill(server.Pid, SIGKILL);
    }
    if (!log.empty())
      sys::fs::remove(log);
  }
  void write(uint32_t address, StringRef bytes) {
    for (; !bytes.empty();
         bytes = bytes.drop_front(std::min(chunk, bytes.size()))) {
      auto part = bytes.take_front(chunk);
      auto place =
          utohexstr(address, true) + "," + utohexstr(part.size(), true);
      order("M" + place + ":" + toHex(part, true),
            "write memory at 0x" + utohexstr(address));
      if (request("m" + place) != toHex(part, true))
        fail("memory at 0x" + utohexstr(address) +
             " does not keep its contents");
      address += part.size();
    }
  }
  // Registers of the system do not read back what was written.
  void writeSystem(uint32_t address, uint32_t value) {
    char bytes[4];
    support::endian::write32le(bytes, value);
    order("M" + utohexstr(address, true) +
              ",4:" + toHex(StringRef(bytes, 4), true),
          "write register 0x" + utohexstr(address));
  }
  void setRegister(unsigned number, uint32_t value) {
    char bytes[4];
    support::endian::write32le(bytes, value);
    order("P" + utohexstr(number, true) + "=" +
              toHex(StringRef(bytes, 4), true),
          "set a processor register");
  }
  std::vector<uint32_t> registers() {
    auto bytes = fromHex(StringRef(request("g")).take_front(16 * 8));
    if (bytes.size() != 64)
      fail("cannot read the processor registers");
    std::vector<uint32_t> out;
    for (size_t i = 0; i < 64; i += 4)
      out.push_back(support::endian::read32le(bytes.data() + i));
    return out;
  }
  // Returns false if the program had to be interrupted.
  bool resume(seconds limit) {
    sendPacket("c");
    auto stopped = receive(limit);
    bool finished = stopped.has_value();
    if (!finished) {
      send("\x03");
      stopped = receive(seconds(5));
    }
    if (!stopped || (stopped->front() != 'S' && stopped->front() != 'T'))
      fail("cannot stop the program on the board");
    return finished;
  }
  // Lets the program in flash start again. All results are in by now, so that
  // it does not matter if the connection ends with it.
  void reset() {
    try {
      sendPacket("Me000ed0c,4:0400fa05");
      receive(milliseconds(500));
    } catch (Error &) {
    }
  }
};

struct Directory {
  SmallString<128> path;
  Directory() {
    if (auto ec = sys::fs::createUniqueDirectory("alloy-board", path))
      throw Error{ec.message()};
  }
  ~Directory() { sys::fs::remove_directories(path); }
  std::string file(StringRef name) const {
    auto out = path;
    sys::path::append(out, name);
    return out.str().str();
  }
  void write(StringRef name, StringRef text) const {
    std::error_code ec;
    raw_fd_ostream out(file(name), ec);
    out << text;
    out.close();
    if (ec || out.has_error()) {
      out.clear_error();
      throw Error{"cannot write " + file(name)};
    }
  }
};
std::string program(StringRef name) {
  auto path = findTool(name);
  if (!path)
    throw Error{"cannot find " + name.str() + " on PATH"};
  return *path;
}
object::ELF32LEObjectFile open(MemoryBufferRef image) {
  auto file = object::ELF32LEObjectFile::create(image);
  if (!file)
    throw Error{toString(file.takeError())};
  return std::move(*file);
}
void load(Session &board, const object::ELF32LEObjectFile &file) {
  auto segments = file.getELFFile().program_headers();
  if (!segments)
    throw Error{toString(segments.takeError())};
  for (auto &segment : *segments) {
    if (segment.p_type != ELF::PT_LOAD || !segment.p_filesz)
      continue;
    auto bytes = file.getELFFile().getSegmentContents(segment);
    if (!bytes)
      throw Error{toString(bytes.takeError())};
    board.write(segment.p_paddr, toStringRef(*bytes));
  }
  // Nothing of the previous program may go on: no exception that it was
  // handling, no timer and no enabled or pending interrupt.
  board.writeSystem(0xe000e010, 0);
  for (uint32_t i = 0; i < 5; ++i) {
    board.writeSystem(0xe000e180 + 4 * i, 0xffffffff);
    board.writeSystem(0xe000e280 + 4 * i, 0xffffffff);
  }
  board.writeSystem(0xe000ed04, 0x0a000000);
  board.writeSystem(0xe000ed28, 0xffffffff);
  board.writeSystem(0xe000ed0c, 0x05fa0002);
  // Let the program handle its faults. The debug server would stop before.
  board.writeSystem(0xe000edfc, 0x01000000);
  constexpr unsigned marker = 4, sp = 13, lr = 14, pc = 15, xpsr = 25;
  board.setRegister(marker, 0);
  board.setRegister(xpsr, 0x01000000);
  board.setRegister(sp, 0x30060000);
  board.setRegister(lr, 0xffffffff);
  board.setRegister(pc, file.getELFFile().getHeader().e_entry & ~1u);
}
// The function at an address, as the source calls it.
std::string function(const object::ELF32LEObjectFile &file, uint32_t address) {
  for (auto symbol : file.symbols()) {
    auto type = symbol.getType();
    auto start = symbol.getAddress();
    auto name = symbol.getName();
    if (!type || !start || !name) {
      consumeError(type.takeError());
      consumeError(start.takeError());
      consumeError(name.takeError());
      continue;
    }
    auto first = *start & ~uint64_t(1);
    if (*type == object::SymbolRef::ST_Function && address >= first &&
        address < first + symbol.getSize()) {
      StringRef text = *name;
      if (text == "main")
        return " in the test";
      text.consume_front("alloy.");
      return " in " + text.str();
    }
  }
  return "";
}
std::string exception(uint32_t number, uint32_t address, uint32_t faults,
                      const object::ELF32LEObjectFile &file) {
  if (faults & 0x00100000)
    return "stack overflow";
  auto place = " at 0x" + utohexstr(address, true) + function(file, address);
  if (number >= 15)
    return "interrupt " + std::to_string(number) + " has no handler";
  return (number == 3 ? "hard fault"
                      : "unexpected exception " + std::to_string(number)) +
         place + ", fault status 0x" + utohexstr(faults, true);
}
} // namespace

int testOnBoard(const Analysis &analysis, const std::vector<Text> &names,
                function_ref<BoardTest(size_t, Text)> compile) {
  constexpr seconds limit(10);
  size_t failed = 0, skipped = 0;
  try {
    Directory work;
    auto clang = program("clang"), linker = program("ld.lld");
    work.write("layout.ld", layout);
    work.write("startup.S", startup);
    if (!names.empty() &&
        runTool({clang, "--target=" + std::string(targetName(analysis.target)),
                 "-mcpu=" + targetCpu(analysis.target),
                 hardFloat(analysis.target) ? "-mfloat-abi=hard"
                                            : "-mfloat-abi=soft",
                 "-c", work.file("startup.S"), "-o", work.file("startup.o")}))
      return 2;
    std::vector<std::string> objects;
    for (auto &input : analysis.linkInputs) {
      if (names.empty() || sys::fs::is_directory(input))
        continue;
      auto command =
          inputCommand(input, analysis.linkInputs, analysis.optimization, false,
                       analysis.target);
      objects.push_back(input);
      if (command.empty())
        continue;
      objects.back() =
          work.file("input" + std::to_string(objects.size()) + ".o");
      command.front() = clang;
      command.push_back(objects.back());
      if (runTool(command))
        return 1;
    }
    // Last, so that a library among the inputs can replace its helpers.
    if (!names.empty()) {
      objects.push_back(work.file("runtime.a"));
      if (buildRuntime(analysis.target, objects.back()))
        return 2;
    }
    std::optional<Session> board;
    for (size_t i = 0; i < names.size(); ++i) {
      auto finish = [&](StringRef outcome) {
        outs() << outcome << " " << names[i] << "\n";
        outs().flush();
      };
      auto test = compile(i, work.file("test.o"));
      if (test.status == 2)
        return 2;
      if (!test.skipped.empty()) {
        ++skipped;
        finish("SKIP");
        errs() << "  " << test.skipped << "\n";
        continue;
      }
      std::string problem;
      auto image = work.file("test.elf");
      std::vector<std::string> link{linker,
                                    "-T",
                                    work.file("layout.ld"),
                                    "--gc-sections",
                                    "--no-undefined",
                                    work.file("startup.o"),
                                    work.file("test.o")};
      link.insert(link.end(), objects.begin(), objects.end());
      link.insert(link.end(), {"-o", image});
      if (test.status || runTool(link)) {
        ++failed;
        finish("FAIL");
        continue;
      }
      auto bytes = MemoryBuffer::getFile(image);
      if (!bytes)
        throw Error{"cannot read " + image};
      auto file = open(**bytes);
      if (!board)
        board.emplace().start(analysis.probe);
      load(*board, file);
      bool finished = board->resume(limit);
      auto r = board->registers();
      if (!finished)
        problem = "no result after " + std::to_string(limit.count()) +
                  " seconds, stopped at 0x" + utohexstr(r[15], true) +
                  function(file, r[15]) + "\n";
      else if (r[4] != magic)
        problem = "stopped unexpectedly at 0x" + utohexstr(r[15], true) +
                  function(file, r[15]) + "\n";
      else if (r[0] == 2 && r[1] < test.messages.size())
        problem = test.messages[r[1]];
      else if (r[0] != 1)
        problem = exception(r[1], r[2], r[3], file) + "\n";
      errs() << problem;
      failed += !problem.empty();
      finish(problem.empty() ? "PASS" : "FAIL");
    }
    if (board)
      board->reset();
  } catch (Error &error) {
    errs() << error.message << "\n";
    return 2;
  }
  outs() << names.size() - failed - skipped << " passed, " << failed
         << " failed";
  if (skipped)
    outs() << ", " << skipped << " skipped";
  outs() << "\n";
  return failed ? 1 : 0;
}
} // namespace alloy
