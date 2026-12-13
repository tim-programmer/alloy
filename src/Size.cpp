#include "Frontend.h"
#include <llvm/BinaryFormat/Magic.h>
#include <llvm/Object/ELF.h>
#include <llvm/Support/MemoryBuffer.h>

namespace alloy {
namespace {
// A flat image also pays for alignment holes between loadable ranges.
struct Extent {
  uint64_t first = UINT64_MAX, last = 0;
  void add(uint64_t start, uint64_t length) {
    if (length) {
      first = std::min(first, start);
      last = std::max(last, start + length);
    }
  }
  uint64_t bytes() const { return last ? last - first : 0; }
};
} // namespace

bool reportSize(Text path, Text name, const Budget &limits) {
  using namespace llvm;
  auto error = [&](const Twine &message) {
    errs() << name << ": " << message << "\n";
    return false;
  };
  auto input = MemoryBuffer::getFile(StringRef(path));
  if (!input)
    return error(input.getError().message());
  auto bytes = (*input)->getBuffer();
  if (identify_magic(bytes) != file_magic::elf_executable ||
      bytes.size() < sizeof(ELF::Elf32_Ehdr) ||
      bytes[ELF::EI_CLASS] != ELF::ELFCLASS32 ||
      bytes[ELF::EI_DATA] != ELF::ELFDATA2LSB)
    return error("expected a linked little-endian ELF32 firmware image");
  auto elf = object::ELF32LEFile::create(bytes);
  if (!elf)
    return error(toString(elf.takeError()));
  auto machine = elf->getHeader().e_machine;
  bool arm = machine == ELF::EM_ARM;
  if (!arm && machine != ELF::EM_RISCV)
    return error("expected Arm or RISC-V firmware");
  auto headers = elf->program_headers();
  if (!headers)
    return error(toString(headers.takeError()));
  Extent image, flash, ram;
  auto inSram = [](uint32_t addr) {
    return addr >= 0x20000000 && addr < 0x40000000;
  };
  for (auto &p : *headers) {
    if (p.p_type != ELF::PT_LOAD)
      continue;
    uint64_t file = p.p_filesz, memory = p.p_memsz;
    if (file > memory || (file && p.p_offset + file > bytes.size()) ||
        p.p_vaddr + memory > (1ULL << 32) || p.p_paddr + file > (1ULL << 32))
      return error("invalid ELF load segment");
    image.add(p.p_paddr, file);
    bool writable = p.p_flags & ELF::PF_W;
    if (arm ? inSram(p.p_vaddr) : writable)
      ram.add(p.p_vaddr, memory);
    if (arm ? !inSram(p.p_paddr) : (!writable || p.p_paddr != p.p_vaddr))
      flash.add(p.p_paddr, file);
  }
  if (!image.bytes())
    return error("no loadable image");
  outs() << name << "  image=" << image.bytes() << "  flash=" << flash.bytes()
         << "  ram=" << ram.bytes() << " bytes\n";
  bool ok = true;
  auto check = [&](Text region, uint64_t used, std::optional<uint64_t> limit) {
    if (limit && used > *limit)
      ok = error(Twine(StringRef(region)) + " budget exceeded (" + Twine(used) +
                 " > " + Twine(*limit) + " bytes)");
  };
  check("image", image.bytes(), limits.image);
  check("flash", flash.bytes(), limits.flash);
  check("ram", ram.bytes(), limits.ram);
  return ok;
}
} // namespace alloy
