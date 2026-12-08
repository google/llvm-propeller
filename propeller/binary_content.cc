// Copyright 2026 The Propeller Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "propeller/binary_content.h"

#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/DebugInfo/DWARF/DWARFContext.h"
#include "llvm/Object/BBAddrMap.h"
#include "llvm/Object/ELF.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Object/ELFTypes.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/ErrorOr.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FormatAdapters.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/MemoryBufferRef.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include "propeller/addr2cu.h"
#include "propeller/status_macros.h"  // Included for macros.

namespace {
using ::propeller::BinaryContent;

// Find relocatable ko file's text section index and store it in
// BinaryContent::kernel_module::text_section_index. We only care the first
// section that have SHF_EXECINSTR and SHF_ALLOC flags. This is similar to
// https://source.corp.google.com/h/prodkernel/kernel/release/11xx/+/next:kernel/module.c;l=2514;bpv=1;bpt=0;drc=1e08480468356a0d443f12e97798fbfdc906e76b
//
// (In addition, we require this section to be named ".text". If ".text" is
// not the first such section, we need to do extra alignment calculations for
// the layout, which we choose not to implement here.)
//
// We also create a segment using the section's (offset, address, size).
template <class ELFT>
absl::Status FindRelocatableTextSectionToFillSegment(
    const llvm::object::ELFFile<ELFT>& elf_file,
    BinaryContent& binary_content) {
  llvm::Expected<typename ELFT::ShdrRange> sections = elf_file.sections();
  if (!sections) {
    return absl::FailedPreconditionError(
        "failed to read section list from elf object file");
  }
  for (const typename ELFT::Shdr& shdr : *sections) {
    llvm::Expected<llvm::StringRef> section_name =
        elf_file.getSectionName(shdr);
    if (!section_name) continue;
    uint32_t mask = llvm::ELF::SHF_EXECINSTR | llvm::ELF::SHF_ALLOC;
    if ((shdr.sh_flags & mask) != mask) continue;
    // Relocatable objects do not have "segments", so we use section's
    // address/size/offset fields to create segment data.
    if (*section_name == ".text") {
      // sh_offset, sh_addr and sh_size are of type
      // packed_endian_specific_integral, must use conversion operator method to
      // access its value.
      binary_content.segments.push_back(BinaryContent::Segment{
          .offset = typename ELFT::Off::value_type(shdr.sh_offset),
          .vaddr = typename ELFT::Addr::value_type(shdr.sh_addr),
          .memsz = typename ELFT::Word::value_type(shdr.sh_size)});
      binary_content.kernel_module->text_section_index =
          std::distance(sections->begin(), &shdr);
      return absl::OkStatus();
    }
  }
  return absl::NotFoundError(
      "\".text\" section with EXECINSTR | ALLOC flags not found: ");
}

template <class ELFT>
class ELFFileUtil : public ::propeller::ELFFileUtilBase {
 public:
  explicit ELFFileUtil(const llvm::object::ObjectFile* object) {
    const llvm::object::ELFObjectFile<ELFT>* elf_object =
        llvm::dyn_cast<const llvm::object::ELFObjectFile<ELFT>,
                       const llvm::object::ObjectFile>(object);
    if (elf_object) elf_file_ = &elf_object->getELFFile();
  }

  std::string GetBuildId() override;

  absl::Status ReadLoadableSegments(BinaryContent& binary_content) override;

  absl::Status InitializeKernelModule(BinaryContent& binary_content) override;

 private:
  const llvm::object::ELFFile<ELFT>* elf_file_ = nullptr;

  absl::StatusOr<const typename ELFT::Shdr*> FindSection(
      llvm::StringRef section_name) const;
};

// TODO(shenhan): remove the following code once it is upstreamed.
template <class ELFT>
std::string ELFFileUtil<ELFT>::GetBuildId() {
  if (!elf_file_) return "";
  auto hex_to_char = [](uint8_t v) -> char {
    if (v < 10) return '0' + v;
    return 'a' + (v - 10);
  };
  std::vector<std::string> build_ids;
  for (const typename ELFT::Shdr& shdr :
       llvm::cantFail(elf_file_->sections())) {
    llvm::Expected<llvm::StringRef> section_name =
        elf_file_->getSectionName(shdr);
    if (!section_name || shdr.sh_type != llvm::ELF::SHT_NOTE ||
        (*section_name != kBuildIDSectionName &&
         *section_name != kKernelBuildIDSectionName))
      continue;
    llvm::Error err = llvm::Error::success();
    for (const typename ELFT::Note& note : elf_file_->notes(shdr, err)) {
      llvm::StringRef r = note.getName();
      if (r == kBuildIdNoteName) {
        llvm::ArrayRef<uint8_t> build_id = note.getDesc(shdr.sh_addralign);
        std::string build_id_str(build_id.size() * 2, '0');
        int k = 0;
        for (uint8_t t : build_id) {
          build_id_str[k++] = hex_to_char((t >> 4) & 0xf);
          build_id_str[k++] = hex_to_char(t & 0xf);
        }
        build_ids.push_back(std::move(build_id_str));
      }
    }
    if (errorToBool(std::move(err)))
      LOG(WARNING) << "error happened iterating note entries in '"
                   << section_name->str() << "'";
  }
  if (build_ids.empty()) return "";
  if (build_ids.size() > 1) {
    LOG(WARNING) << "more than 1 build id entries found in the binary, only "
                    "the first one will be returned";
  }
  return build_ids.front();
}

template <class ELFT>
absl::Status ELFFileUtil<ELFT>::ReadLoadableSegments(
    BinaryContent& binary_content) {
  CHECK(elf_file_);
  if (binary_content.is_relocatable &&
      binary_content.kernel_module.has_value()) {
    RETURN_IF_ERROR(FindRelocatableTextSectionToFillSegment<ELFT>(
        *elf_file_, binary_content));
    return absl::OkStatus();
  }
  auto program_headers = elf_file_->program_headers();
  if (!program_headers) {
    return absl::FailedPreconditionError(
        (llvm::Twine(binary_content.file_name) +
         " does not have program headers")
            .str());
  }

  for (const typename ELFT::Phdr& phdr : *program_headers) {
    if (phdr.p_type != llvm::ELF::PT_LOAD ||
        ((phdr.p_flags & llvm::ELF::PF_X) == 0))
      continue;

    binary_content.segments.push_back(
        {phdr.p_offset, phdr.p_vaddr, phdr.p_memsz});
  }
  if (binary_content.segments.empty()) {
    return absl::FailedPreconditionError(
        (llvm::Twine("No loadable and executable segments found in '") +
         binary_content.file_name + "'")
            .str());
  }
  return absl::OkStatus();
}

template <class ELFT>
absl::StatusOr<const typename ELFT::Shdr*> ELFFileUtil<ELFT>::FindSection(
    llvm::StringRef section_name) const {
  llvm::Expected<llvm::ArrayRef<typename ELFT::Shdr>> sections =
      elf_file_->sections();
  if (!sections) {
    return absl::FailedPreconditionError(
        (llvm::Twine("Failed to get sections from the ELF file: ") +
         llvm::toString(sections.takeError()))
            .str());
  }
  for (const typename ELFT::Shdr& shdr : *sections) {
    llvm::Expected<llvm::StringRef> sn = elf_file_->getSectionName(shdr);
    if (!sn) continue;
    if (*sn == section_name) return &shdr;
  }
  return absl::NotFoundError(
      (llvm::Twine("Section not found: ") + section_name).str());
}

template <class ELFT>
absl::Status ELFFileUtil<ELFT>::InitializeKernelModule(
    BinaryContent& binary_content) {
  absl::StatusOr<const typename ELFT::Shdr*> this_module_section =
      FindSection(kLinkOnceSectionName);
  if (!this_module_section.ok()) return this_module_section.status();

  ASSIGN_OR_RETURN(const auto& modinfo_section,
                   FindSection(kModInfoSectionName));
  int modinfo_section_index = std::distance(
      llvm::cantFail(elf_file_->sections()).begin(), modinfo_section);

  const typename ELFT::Shdr& modinfo =
      llvm::cantFail(elf_file_->sections())[modinfo_section_index];
  llvm::Expected<llvm::ArrayRef<uint8_t>> modinfo_data =
      elf_file_->getSectionContents(modinfo);
  if (!modinfo_data) {
    return absl::FailedPreconditionError(
        "failed to get data for .modinfo section");
  }

  binary_content.kernel_module = BinaryContent::KernelModule{};
  llvm::StringRef section_content(
      reinterpret_cast<const char*>(modinfo_data->data()),
      modinfo_data->size());
  ASSIGN_OR_RETURN(binary_content.kernel_module->modinfo,
                   ParseModInfoSectionContent(section_content));
  if (auto name = binary_content.kernel_module->modinfo.find("name");
      name != binary_content.kernel_module->modinfo.end()) {
    LOG(INFO) << "Found kernel module name: " << name->second.str();
  }
  if (auto desc = binary_content.kernel_module->modinfo.find("description");
      desc != binary_content.kernel_module->modinfo.end())
    LOG(INFO) << "Found kernel module description: " << desc->second.str();
  return absl::OkStatus();
}

// Returns an AArch64 binary's thunk symbols by reading from its symbol table.
// These are returned as a map from the thunk's address to the thunk symbol.
std::map<uint64_t, llvm::object::ELFSymbolRef> ReadAArch64ThunkSymbols(
    const BinaryContent& binary_content) {
  std::map<uint64_t, llvm::object::ELFSymbolRef> thunks;
  for (const auto& [address, symbols] : ReadSymbolTable(binary_content)) {
    for (const llvm::object::ELFSymbolRef& symbol : symbols) {
      llvm::StringRef name = llvm::cantFail(symbol.getName());
      if (!(name.starts_with("__AArch64ADRPThunk_") ||
            name.starts_with("__AArch64AbsLongThunk_"))) {
        continue;
      }

      thunks.insert({address, symbol});
      break;
    }
  }
  return thunks;
}

// Note on Linux kernel layout:
// The `_text` symbol and the `.text` section address are completely different:
//  - The `_text` symbol marks the start of the kernel image in virtual memory,
//    and its address is identical to the first executable segment
//    (`segments[0].vaddr`, e.g. `.head.text` on ARM64).
//  - The `_stext` ("Start of Text") symbol marks the beginning of the primary
//    `.text` section, and its address is identical to the `.text` section
//    header address.
//  - There may be a gap between `_stext` (or the `.text` section address) and
//    `_text` (or the address of the first executable segment). On ARM64, for
//    instance, `.head.text` precedes `.text`, creating a gap (typically 64 KB).
//
// Linux `perf` anchors kernel memory maps at `[kernel.kallsyms]_text` (the
// `_text` symbol / `segments[0].vaddr`), while Android `simpleperf` anchors at
// `[kernel.kallsyms]_stext` (the `_stext` symbol / `.text` section).
//
// Returns the gap (offset) between `_stext` (or the `.text` section address)
// and `_text` (or the first executable segment `segments[0].vaddr`). Used for
// kernel address translation when the perf mmap is anchored to
// [kernel.kallsyms]_stext.
std::optional<uint64_t> GetKernelStextOffset(
    const BinaryContent& binary_content) {
  // 1. Determine base address (`_text`), falling back to `segments[0].vaddr`.
  // The `_text` symbol's address is identical to the start of the first
  // executable segment (`segments[0].vaddr`), allowing safe fallback if `_text`
  // is not found.
  std::optional<uint64_t> base_addr;
  if (auto text_addr =
          propeller::GetSymbolAddress(*binary_content.object_file, "_text");
      text_addr.ok()) {
    base_addr = *text_addr;
  } else if (!binary_content.segments.empty()) {
    base_addr = binary_content.segments[0].vaddr;
  }
  if (!base_addr.has_value()) return std::nullopt;

  // 2. Determine `_stext` address, falling back to the `.text` section header.
  // The `_stext` symbol's address is identical to the `.text` section header
  // address, allowing safe fallback if `_stext` is not found.
  std::optional<uint64_t> stext_addr;
  if (auto addr =
          propeller::GetSymbolAddress(*binary_content.object_file, "_stext");
      addr.ok()) {
    stext_addr = *addr;
  } else {
    for (const llvm::object::SectionRef& section :
         binary_content.object_file->sections()) {
      llvm::Expected<llvm::StringRef> name = section.getName();
      if (name && *name == ".text") {
        stext_addr = section.getAddress();
        break;
      }
    }
  }

  // Calculate the gap between `_stext` (or `.text` section address) and `_text`
  // (or the address of the first executable segment).
  if (stext_addr.has_value() && *stext_addr >= *base_addr) {
    return *stext_addr - *base_addr;
  }
  return std::nullopt;
}
}  // namespace

namespace propeller {
llvm::DenseMap<uint64_t, llvm::SmallVector<llvm::object::ELFSymbolRef>>
ReadSymbolTable(const BinaryContent& binary_content) {
  llvm::DenseMap<uint64_t, llvm::SmallVector<llvm::object::ELFSymbolRef>>
      symtab;
  for (llvm::object::SymbolRef sr : binary_content.object_file->symbols()) {
    llvm::object::ELFSymbolRef symbol(sr);
    uint8_t stt = symbol.getELFType();
    if (stt != llvm::ELF::STT_FUNC) continue;
    llvm::Expected<uint64_t> address = sr.getAddress();
    if (!address || !*address) continue;
    llvm::Expected<llvm::StringRef> func_name = symbol.getName();
    if (!func_name) continue;
    const uint64_t func_size = symbol.getSize();
    if (func_size == 0) continue;

    auto& addr_sym_list = symtab[*address];
    // Check whether there are already symbols on the same address, if so make
    // sure they have the same size and thus they can be aliased.
    bool check_size_ok = true;
    for (auto& sym_ref : addr_sym_list) {
      uint64_t sym_size = llvm::object::ELFSymbolRef(sym_ref).getSize();
      if (func_size != sym_size) {
        LOG(WARNING) << "Multiple function symbols on the same address with "
                        "different size: 0x"
                     << llvm::utohexstr(*address) << ": '" << func_name->str()
                     << "(" << func_size << ")' and '"
                     << llvm::cantFail(sym_ref.getName()).str() << "("
                     << sym_size << ")', the former will be dropped.";
        check_size_ok = false;
        break;
      }
    }
    if (check_size_ok) addr_sym_list.push_back(sr);
  }
  return symtab;
}

std::map<uint64_t, llvm::object::ELFSymbolRef> ReadThunkSymbols(
    const BinaryContent& binary_content) {
  if (binary_content.object_file->getArch() != llvm::Triple::aarch64) return {};

  return ReadAArch64ThunkSymbols(binary_content);
}

absl::StatusOr<BbAddrMapData> ReadBbAddrMap(
    const BinaryContent& binary_content, const BbAddrMapReadOptions& options) {
  auto* elf_object = llvm::dyn_cast<llvm::object::ELFObjectFileBase>(
      binary_content.object_file.get());
  CHECK_NE(elf_object, nullptr);
  std::vector<llvm::object::PGOAnalysisMap> pgo_analyses;
  llvm::Expected<std::vector<llvm::object::BBAddrMap>> bb_addr_map =
      elf_object->readBBAddrMap(
          binary_content.kernel_module.has_value()
              ? std::optional<unsigned>(
                    binary_content.kernel_module->text_section_index)
              : std::nullopt,
          options.read_pgo_analyses ? &pgo_analyses : nullptr);
  if (!bb_addr_map) {
    return absl::InternalError(
        llvm::formatv(
            "Failed to read the LLVM_BB_ADDR_MAP section from {0}: {1}.",
            binary_content.file_name,
            llvm::fmt_consume(bb_addr_map.takeError()))
            .str());
  }
  if (bb_addr_map->empty()) {
    return absl::FailedPreconditionError(
        llvm::formatv(
            "'{0}' does not have a non-empty LLVM_BB_ADDR_MAP section.",
            binary_content.file_name)
            .str());
  }
  return BbAddrMapData{
      .bb_addr_maps = *std::move(bb_addr_map),
      .pgo_analyses = options.read_pgo_analyses
                          ? std::make_optional(std::move(pgo_analyses))
                          : std::nullopt};
}

llvm::DenseMap<uint64_t, FunctionSymbolInfo> GetSymbolInfoMap(
    const BinaryContent& binary_content) {
  auto symtab = ReadSymbolTable(binary_content);
  // Pre-size `symbol_info_map` to `symtab.size()` to avoid O(N^2) linear
  // probing clustering when iterating `symtab` (hash-ordered) and inserting
  // into another DenseMap with the same key type and deterministic hash.
  llvm::DenseMap<uint64_t, FunctionSymbolInfo> symbol_info_map(symtab.size());
  for (const auto& [address, symbols] : symtab) {
    FunctionSymbolInfo symbol_info;
    for (const llvm::object::ELFSymbolRef sr : symbols) {
      symbol_info.aliases.push_back(llvm::cantFail(sr.getName()));
      symbol_info.section_name = llvm::cantFail(
          llvm::cantFail(symbols.front().getSection())->getName());
    }
    symbol_info_map.try_emplace(address, std::move(symbol_info));
  }
  return symbol_info_map;
}

absl::StatusOr<llvm::DenseMap<llvm::StringRef, llvm::StringRef>>
ELFFileUtilBase::ParseModInfoSectionContent(llvm::StringRef section_content) {
  // .modinfo section is arranged as <key>=<value> pairs, with \0 as separators,
  // the last <key>=<value> pair also ends with \0.
  if (section_content.empty())
    return absl::FailedPreconditionError("empty .modinfo section");
  llvm::DenseMap<llvm::StringRef, llvm::StringRef> modinfo;
  const char *q, *eq, *p = section_content.data();
  const char* end = p + section_content.size();
  while (p < end) {
    q = p;
    eq = p;
    while (q != end && *q != '\0') ++q;
    if (p == q) {
      return absl::FailedPreconditionError(
          "malformed .modinfo entry: entry is empty");
    }
    if (q == end) {
      return absl::FailedPreconditionError(
          "malformed .modinfo entry: entry does not end properly");
    }
    while (eq != q && *eq != '=') ++eq;
    if (*eq != '=') {
      return absl::FailedPreconditionError(
          "malformed .modinfo entry: entry does not contain '='");
    }
    if (eq != p && eq != q) {
      CHECK(eq > p);
      CHECK(eq < q);
      modinfo.try_emplace(llvm::StringRef(p, eq - p), llvm::StringRef(eq + 1));
    } else {
      return absl::FailedPreconditionError(
          "malformed .modinfo entry: entry contains only key or value");
    }
    p = q + 1;
    // Some entries may have multiple \0s at the end, move 'p' over these
    // extraneous \0s.
    while (p != end && *p == '\0') ++p;
  }
  if (modinfo.empty()) {
    return absl::FailedPreconditionError(
        "nothing meaningful in .modinfo section");
  }
  return modinfo;
}

std::unique_ptr<ELFFileUtilBase> CreateELFFileUtil(
    const llvm::object::ObjectFile* object_file) {
  if (!object_file) return nullptr;
  llvm::StringRef content = object_file->getData();
  const char* elf_start = content.data();

  if (content.size() <= strlen(llvm::ELF::ElfMagic) ||
      strncmp(elf_start, llvm::ELF::ElfMagic, strlen(llvm::ELF::ElfMagic))) {
    LOG(ERROR) << "Not a valid ELF file.";
    return nullptr;
  }
  const char elf_class = elf_start[llvm::ELF::EI_CLASS];
  const char elf_data = elf_start[llvm::ELF::EI_DATA];
  if (elf_class == llvm::ELF::ELFCLASS32 &&
      elf_data == llvm::ELF::ELFDATA2LSB) {
    return std::make_unique<ELFFileUtil<llvm::object::ELF32LE>>(object_file);
  } else if (elf_class == llvm::ELF::ELFCLASS32 &&
             elf_data == llvm::ELF::ELFDATA2MSB) {
    return std::make_unique<ELFFileUtil<llvm::object::ELF32BE>>(object_file);
  } else if (elf_class == llvm::ELF::ELFCLASS64 &&
             elf_data == llvm::ELF::ELFDATA2LSB) {
    return std::make_unique<ELFFileUtil<llvm::object::ELF64LE>>(object_file);
  } else if (elf_class == llvm::ELF::ELFCLASS64 &&
             elf_data == llvm::ELF::ELFDATA2MSB) {
    return std::make_unique<ELFFileUtil<llvm::object::ELF64BE>>(object_file);
  }
  LOG(ERROR) << "Unrecognized ELF file data.";
  return nullptr;
}

// Initializes BinaryContent object:
//  - setup file content memory buffer
//  - setup object file pointer
//  - setup "PIE" bit
//  - read loadable and executable segments
absl::StatusOr<std::unique_ptr<BinaryContent>> GetBinaryContent(
    llvm::StringRef binary_file_name) {
  auto binary_content = std::make_unique<BinaryContent>();
  llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> file =
      llvm::MemoryBuffer::getFile(binary_file_name);
  if (!file) {
    return absl::FailedPreconditionError((llvm::Twine("Failed to read file '") +
                                          binary_file_name +
                                          "': " + file.getError().message())
                                             .str());
  }
  llvm::Expected<std::unique_ptr<llvm::object::ObjectFile>> obj =
      llvm::object::ObjectFile::createELFObjectFile(
          llvm::MemoryBufferRef(*(*file)));
  if (!obj) {
    std::string error_message;
    llvm::raw_string_ostream raw_string_ostream(error_message);
    raw_string_ostream << obj.takeError();
    return absl::FailedPreconditionError(
        (llvm::Twine("Not a valid ELF file '") + binary_file_name +
         "': " + raw_string_ostream.str())
            .str());
  }
  llvm::object::ELFObjectFileBase* elf_obj =
      llvm::dyn_cast<llvm::object::ELFObjectFileBase, llvm::object::ObjectFile>(
          (*obj).get());
  if (!elf_obj) {
    return absl::FailedPreconditionError(
        (llvm::Twine("Not a valid ELF file '") + binary_file_name + "'.")
            .str());
  }
  binary_content->file_name = binary_file_name;
  binary_content->file_content = std::move(*file);
  binary_content->object_file = std::move(*obj);

  std::string dwp_file =
      (llvm::Twine(binary_content->file_name) + ".dwp").str();
  if (!llvm::sys::fs::exists(dwp_file)) dwp_file = "";
  binary_content->dwp_file_name = dwp_file;
  absl::StatusOr<std::unique_ptr<llvm::DWARFContext>> dwarf_context =
      CreateDWARFContext(*binary_content->object_file, dwp_file);
  if (dwarf_context.ok()) {
    binary_content->dwarf_context = std::move(*dwarf_context);
  } else {
    LOG(WARNING) << "Failed to create DWARF context: " << dwarf_context.status()
                 << "\nNo module names wil be available";
  }

  binary_content->is_pie = (elf_obj->getEType() == llvm::ELF::ET_DYN);
  LOG(INFO) << "'" << binary_file_name.str()
            << "' is PIE: " << binary_content->is_pie;

  binary_content->is_relocatable = (elf_obj->getEType() == llvm::ELF::ET_REL);
  LOG(INFO) << "'" << binary_file_name.str()
            << "' is relocatable: " << binary_content->is_relocatable;

  std::unique_ptr<ELFFileUtilBase> elf_file_util =
      CreateELFFileUtil(binary_content->object_file.get());
  CHECK(elf_file_util != nullptr);
  binary_content->build_id = elf_file_util->GetBuildId();
  if (!binary_content->build_id.empty())
    LOG(INFO) << "Build Id found in '" << binary_file_name.str()
              << "': " << binary_content->build_id;

  if (binary_content->is_relocatable) {
    if (!absl::EndsWith(binary_content->file_name, ".ko")) {
      return absl::FailedPreconditionError(
          "Only support kernel module (.ko) relocatable objects");
    }
    RETURN_IF_ERROR(elf_file_util->InitializeKernelModule(*binary_content));
  }
  RETURN_IF_ERROR(elf_file_util->ReadLoadableSegments(*binary_content));
  binary_content->kernel_stext_offset = GetKernelStextOffset(*binary_content);
  return binary_content;
}

absl::StatusOr<int64_t> GetSymbolAddress(
    const llvm::object::ObjectFile& object_file, llvm::StringRef symbol_name) {
  const llvm::object::ELFObjectFileBase* elf_object =
      llvm::dyn_cast<const llvm::object::ELFObjectFileBase,
                     const llvm::object::ObjectFile>(&object_file);
  if (elf_object == nullptr) {
    return absl::InvalidArgumentError(
        "The provided object file is not an ELF object file.");
  }
  for (llvm::object::ELFSymbolRef symbol : elf_object->symbols()) {
    llvm::Expected<llvm::StringRef> current_symbol_name = symbol.getName();
    if (!current_symbol_name || *current_symbol_name != symbol_name) {
      continue;
    }
    llvm::Expected<uint64_t> symbol_address = symbol.getAddress();
    if (!symbol_address) {
      LOG(ERROR) << symbol_name.str() << " has no address: "
                 << llvm::toString(symbol_address.takeError());
      continue;
    }
    return *symbol_address;
  }
  return absl::NotFoundError((llvm::Twine(symbol_name) + " not found").str());
}

}  // namespace propeller
