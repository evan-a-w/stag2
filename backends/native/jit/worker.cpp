// Batch host for trusted, terminating Stag programs. Each module and its
// runtime live in their own ORC symbol table and are unloaded together.
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/CompileUtils.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>
#include <utility>
#include <vector>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif
#include <optional>
#include "host.h"
#include "orc_common.hpp"

using namespace llvm;
using namespace llvm::orc;
using Clock = std::chrono::steady_clock;

static raw_ostream *events = &errs();

static int64_t stdoutOffset() {
#ifdef _WIN32
  intptr_t osf = _get_osfhandle(1);
  HANDLE out_h = (osf == -2) ? GetStdHandle(STD_OUTPUT_HANDLE)
               : (osf == -1) ? INVALID_HANDLE_VALUE
               : reinterpret_cast<HANDLE>(osf);
  if (out_h == INVALID_HANDLE_VALUE || out_h == nullptr) return -1;
  LARGE_INTEGER zero{};
  LARGE_INTEGER pos{};
  if (!SetFilePointerEx(out_h, zero, &pos, FILE_CURRENT)) return -1;
  return static_cast<int64_t>(pos.QuadPart);
#else
  return static_cast<int64_t>(lseek(STDOUT_FILENO, 0, SEEK_CUR));
#endif
}

static void checkpoint(int64_t marker) {
  // Older modules use stdio. Current guests write directly to the descriptor.
  const auto offset = std::fflush(stdout) == 0 ? stdoutOffset() : -1;
  *events << "checkpoint " << marker << " " << offset << "\n";
}

static auto micros(Clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
}

struct Generator {
  enum Kind { Archive, Library } kind;
  const char *path;
};

struct Inputs {
  OptimizationLevel level = OptimizationLevel::O0;
  std::optional<JITTargetMachineBuilder> jtmb;
  mutable std::unique_ptr<TargetMachine> machine;

  void optimise(Module &module) const {
    if (level == OptimizationLevel::O0 || !jtmb) return;
    if (!machine) {
      ExitOnError check("stag-jit: ");
      auto builder = *jtmb;
      machine = check(builder.createTargetMachine());
    }
    stag_orc_common::optimiseModule(module, machine.get(), level);
  }

  const char *runtimeBitcode = nullptr;
  std::vector<const char *> objects, bitcode;
  std::vector<Generator> generators;
};

// Trust is attached to one compiler-supplied input, never to the batch.
enum class ModuleUse { Batch, Runtime, Exec };

static std::unique_ptr<Module> parseAndVerify(const char *path, LLVMContext &ctx) {
  SMDiagnostic diagnostic;
  auto module = parseIRFile(path, diagnostic, ctx);
  if (!module) {
    diagnostic.print("stag-jit", errs());
    return nullptr;
  }
  if (verifyModule(*module, &errs()))
    return nullptr;
  return module;
}

static std::unique_ptr<Module> loadModule(const char *path, LLVMContext &ctx, ModuleUse use) {
  auto module = parseAndVerify(path, ctx);
  if (!module) return nullptr;
  // The differential harness registers process-wide exit callbacks whose
  // lifetime exceeds this module. It requires the executable runner.
  for (const char *symbol : {"stag_test_init", "atexit", "at_quick_exit", "stag_exit", "stag_jit_run"}) {
    if (auto *fn = module->getNamedValue(symbol); fn && !fn->use_empty()) {
      errs() << path << ": " << symbol << " requires an isolated executable\n";
      return nullptr;
    }
  }
  if (use == ModuleUse::Batch) {
    for (const char *symbol : {"exit", "stag_rt_exit"}) {
      if (auto *fn = module->getNamedValue(symbol); fn && !fn->use_empty()) {
        errs() << path << ": " << symbol << " requires --exec\n";
        return nullptr;
      }
    }
  }
  return module;
}

static bool compatibleOS(Triple::OSType a, Triple::OSType b) {
  if (a == b) return true;
  // LLVM's process triple on macOS uses Triple::Darwin while Clang emits Triple::MacOSX.
  // Never conflate macOS with iOS/tvOS/watchOS/XROS.
  return (a == Triple::Darwin && b == Triple::MacOSX) ||
         (a == Triple::MacOSX && b == Triple::Darwin);
}

static bool compatibleTriple(const Triple &a, const Triple &b) {
  if (a.str() == b.str()) return true;
  return a.getArch() == b.getArch() &&
         a.getVendor() == b.getVendor() &&
         compatibleOS(a.getOS(), b.getOS()) &&
         a.getEnvironment() == b.getEnvironment();
}

// Minimum baseline CPU and feature set per supported native target so LLVM's
// TTI.areInlineCompatible accepts baseline Clang -O2 C helpers into Stag's
// target-neutral IR without ever copying attributes from a user C function
// (which may carry __attribute__((target(...))) overrides).
// Supported baselines:
// - x86-64 Linux / generic ELF: "x86-64" (x86-64 v1 baseline)
// - x86-64 macOS (Darwin):      "core2" (<10.12) / "penryn" (>=10.12)
// - AArch64 Linux:              "generic" with ARMv8-A + FP/NEON + outline-atomics
// - AArch64 macOS (Darwin):     "apple-m1" with "+ccidx"
static std::pair<std::string, std::string> baselineTarget(const Triple &t) {
  if (t.getArch() == Triple::x86_64) {
    if (t.isOSDarwin())
      return {t.isMacOSXVersionLT(10, 12) ? "core2" : "penryn", ""};
    return {"x86-64", ""};
  }
  if (t.isAArch64()) {
    if (t.isOSDarwin()) return {"apple-m1", "+ccidx"};
    return {"generic", "+fp-armv8,+neon,+outline-atomics,+v8a"};
  }
  return {"", ""};
}

static bool isReservedUserSymbol(StringRef name) {
  for (StringRef exact : {"main", "setjmp", "longjmp", "_setjmp", "_longjmp",
                          "stag_input", "stag_output", "stag_write_file",
                          "__stag_live_host_slot"}) {
    if (name == exact) return true;
  }
  for (StringRef prefix : {"stag_rt_", "stag_str_", "stag_orc_", "stag_vm_",
                           "stag_interop_", "stag_live_", "stag_bg_jit_",
                           "stag_host_", "stag2_", "stag."}) {
    if (name.starts_with(prefix)) return true;
  }
  return false;
}

static bool validateUserSymbols(const Module &src, const char *path) {
  for (const GlobalValue &gv : src.global_values()) {
    if (gv.isDeclaration() || gv.hasLocalLinkage()) continue;
    if (isReservedUserSymbol(gv.getName())) {
      errs() << path << ": user C bitcode cannot define reserved symbol '"
             << gv.getName() << "'\n";
      return false;
    }
  }
  return true;
}

static bool sameAbiType(const Type *a, const Type *b) {
  if (a == b) return true;
  if (a->getTypeID() != b->getTypeID()) return false;
  if (a->isIntegerTy())
    return a->getIntegerBitWidth() == b->getIntegerBitWidth();
  if (a->isPointerTy())
    return a->getPointerAddressSpace() == b->getPointerAddressSpace();
  if (a->isVoidTy() || a->isFloatTy() || a->isDoubleTy() ||
      a->isHalfTy() || a->isBFloatTy() || a->isFP128Ty() ||
      a->isX86_FP80Ty() || a->isPPC_FP128Ty())
    return true;
  return false;
}

static bool hasForbiddenAbiAttr(const AttributeSet &attrs) {
  static constexpr Attribute::AttrKind kForbidden[] = {
      Attribute::StructRet,
      Attribute::ByVal,
      Attribute::ByRef,
      Attribute::InAlloca,
      Attribute::Preallocated,
      Attribute::InReg,
      Attribute::Nest,
      Attribute::SwiftSelf,
      Attribute::SwiftAsync,
      Attribute::SwiftError,
  };
  for (Attribute::AttrKind kind : kForbidden) {
    if (attrs.hasAttribute(kind)) return true;
  }
  return false;
}

static bool extAttrsMatch(bool allowMissingDefExt,
                          bool declSext, bool declZext,
                          bool defSext, bool defZext) {
  if (allowMissingDefExt && !defSext && !defZext) return true;
  return declSext == defSext && declZext == defZext;
}

static bool validateGuestAbi(const Module &dest, const Module &src,
                             const char *path, const Triple &triple) {
  // Unix IR always annotates narrow integers, even on targets such as
  // AArch64 Linux where Clang omits extensions. Win64 IR already matches
  // Clang, so require exact agreement there in both directions.
  const bool allowMissingDefExt = !triple.isOSWindows() &&
      triple.getArch() != Triple::x86_64 && !triple.isOSDarwin();
  for (const Function &decl : dest) {
    if (!decl.isDeclaration()) continue;
    const GlobalValue *gv = src.getNamedValue(decl.getName());
    if (!gv || gv->isDeclaration() || gv->hasLocalLinkage()) continue;
    const Function *def = dyn_cast<Function>(gv);
    if (const auto *alias = dyn_cast<GlobalAlias>(gv)) {
      def = dyn_cast_or_null<Function>(alias->getAliaseeObject());
    }
    if (!def || def->isDeclaration()) {
      errs() << path << ": C ABI symbol '" << decl.getName()
             << "' is not a function definition\n";
      return false;
    }
    if (def->getCallingConv() != CallingConv::C ||
        decl.getCallingConv() != CallingConv::C) {
      errs() << path << ": calling convention mismatch for '" << decl.getName() << "'\n";
      return false;
    }
    const FunctionType *declTy = decl.getFunctionType();
    const FunctionType *defTy = def->getFunctionType();
    if (declTy->isVarArg() != defTy->isVarArg() ||
        !sameAbiType(declTy->getReturnType(), defTy->getReturnType()) ||
        declTy->getNumParams() != defTy->getNumParams()) {
      errs() << path << ": C ABI signature mismatch for '" << decl.getName() << "'\n";
      return false;
    }
    const AttributeList defAttrs = def->getAttributes();
    if (hasForbiddenAbiAttr(defAttrs.getRetAttrs())) {
      errs() << path << ": unsupported C ABI return attribute for '"
             << decl.getName() << "'\n";
      return false;
    }
    for (unsigned i = 0; i < declTy->getNumParams(); ++i) {
      if (hasForbiddenAbiAttr(defAttrs.getParamAttrs(i))) {
        errs() << path << ": unsupported C ABI parameter " << i
               << " attribute for '" << decl.getName() << "'\n";
        return false;
      }
      if (!sameAbiType(declTy->getParamType(i), defTy->getParamType(i))) {
        errs() << path << ": C ABI parameter " << i << " type mismatch for '"
               << decl.getName() << "'\n";
        return false;
      }
      if (!extAttrsMatch(allowMissingDefExt,
                         decl.hasParamAttribute(i, Attribute::SExt),
                         decl.hasParamAttribute(i, Attribute::ZExt),
                         def->hasParamAttribute(i, Attribute::SExt),
                         def->hasParamAttribute(i, Attribute::ZExt))) {
        errs() << path << ": C ABI parameter " << i << " extension mismatch for '"
               << decl.getName() << "'\n";
        return false;
      }
    }
    if (!extAttrsMatch(allowMissingDefExt,
                       decl.hasRetAttribute(Attribute::SExt),
                       decl.hasRetAttribute(Attribute::ZExt),
                       def->hasRetAttribute(Attribute::SExt),
                       def->hasRetAttribute(Attribute::ZExt))) {
      errs() << path << ": C ABI return extension mismatch for '"
             << decl.getName() << "'\n";
      return false;
    }
  }
  return true;
}

static bool validateUserBitcode(
    const Module &dest,
    const std::vector<std::pair<const char *, const Module *>> &sources,
    const Triple *expectedTriple = nullptr,
    const DataLayout *expectedDL = nullptr) {
  if (sources.empty()) return true;
  // Validate that all user C bitcode modules declare identical, non-empty
  // target triples and data layouts (and match LLJIT when running in JIT mode).
  const DataLayout &firstDL = sources.front().second->getDataLayout();
  const Triple firstTriple = sources.front().second->getTargetTriple();
  if (firstDL.isDefault() || firstTriple.str().empty()) {
    errs() << sources.front().first
           << ": user C bitcode must declare target triple and data layout\n";
    return false;
  }
  if (expectedDL && firstDL != *expectedDL) {
    errs() << sources.front().first << ": incompatible data layout for host JIT\n";
    return false;
  }
  if (expectedTriple && !compatibleTriple(firstTriple, *expectedTriple)) {
    errs() << sources.front().first << ": incompatible target triple '"
           << firstTriple.str() << "' for host JIT '" << expectedTriple->str() << "'\n";
    return false;
  }
  if (!dest.getDataLayout().isDefault() && dest.getDataLayout() != firstDL) {
    errs() << "stag-jit: guest module data layout mismatches user C bitcode\n";
    return false;
  }
  if (!dest.getTargetTriple().empty() &&
      !compatibleTriple(dest.getTargetTriple(), firstTriple)) {
    errs() << "stag-jit: guest module target triple mismatches user C bitcode\n";
    return false;
  }
  for (const auto &[srcPath, src] : sources) {
    if (src->getDataLayout().isDefault() || src->getTargetTriple().str().empty()) {
      errs() << srcPath << ": user C bitcode must declare target triple and data layout\n";
      return false;
    }
    if (src->getDataLayout() != firstDL) {
      errs() << srcPath << ": mismatched data layout across user C bitcode inputs\n";
      return false;
    }
    if (src->getTargetTriple().str() != firstTriple.str()) {
      errs() << srcPath << ": mismatched target triple across user C bitcode inputs\n";
      return false;
    }
    if (!validateUserSymbols(*src, srcPath))
      return false;
    if (!validateGuestAbi(dest, *src, srcPath, firstTriple))
      return false;
  }
  return true;
}

static bool linkUserBitcode(Module &dest,
                            std::vector<std::pair<const char *, std::unique_ptr<Module>>> &sources,
                            const Triple *expectedTriple = nullptr,
                            const DataLayout *expectedDL = nullptr) {
  if (sources.empty()) return true;
  std::vector<std::pair<const char *, const Module *>> views;
  views.reserve(sources.size());
  for (const auto &[srcPath, src] : sources)
    views.emplace_back(srcPath, src.get());
  if (!validateUserBitcode(dest, views, expectedTriple, expectedDL))
    return false;
  const DataLayout &firstDL = sources.front().second->getDataLayout();
  const Triple firstTriple = sources.front().second->getTargetTriple();
  if (dest.getDataLayout().isDefault())
    dest.setDataLayout(firstDL);
  if (dest.getTargetTriple().empty())
    dest.setTargetTriple(firstTriple);
  // Stamp the target's baseline CPU and features (never copied from user C
  // functions, which may carry __attribute__((target(...))) overrides) onto
  // Stag's target-neutral definitions so LLVM inlines baseline C helpers
  // while refusing to inline target-specialised C functions into baseline callers.
  auto [cpu, features] = baselineTarget(firstTriple);
  if (!cpu.empty() || !features.empty()) {
    for (Function &fn : dest) {
      if (fn.isDeclaration()) continue;
      if (!cpu.empty() && !fn.hasFnAttribute("target-cpu"))
        fn.addFnAttr("target-cpu", cpu);
      if (!features.empty() && !fn.hasFnAttribute("target-features"))
        fn.addFnAttr("target-features", features);
    }
  }
  Linker linker(dest);
  for (auto &[srcPath, src] : sources) {
    if (linker.linkInModule(std::move(src)))
      return false;
  }
  return !verifyModule(dest, &errs());
}

static int linkBitcodeCommand(int argc, char **argv) {
  const char *outPath = argv[2];
  const char *progPath = argv[3];
  LLVMContext ctx;
  auto dest = parseAndVerify(progPath, ctx);
  if (!dest) return 1;
  std::vector<std::pair<const char *, std::unique_ptr<Module>>> sources;
  sources.reserve(argc - 4);
  for (int i = 4; i < argc; ++i) {
    auto src = parseAndVerify(argv[i], ctx);
    if (!src) return 1;
    sources.emplace_back(argv[i], std::move(src));
  }
  if (!linkUserBitcode(*dest, sources))
    return 1;
  std::error_code ec;
  raw_fd_ostream out(outPath, ec, sys::fs::OF_None);
  if (ec) {
    errs() << outPath << ": " << ec.message() << "\n";
    return 1;
  }
  WriteBitcodeToFile(*dest, out);
  out.flush();
  if (out.has_error()) {
    errs() << outPath << ": " << out.error().message() << "\n";
    out.clear_error();
    return 1;
  }
  return 0;
}

static int run(LLJIT &jit, const Inputs &inputs, char *path, unsigned index, bool offsets, bool quiet,
               int guestArgc = 0, char **guestArgv = nullptr) {
  auto start = Clock::now();
  ExitOnError check(std::string(path) + ": ");
  auto context = std::make_unique<LLVMContext>();
  auto use = guestArgv ? ModuleUse::Exec : ModuleUse::Batch;
  auto module = loadModule(path, *context, use);
  if (!module) return 1;
  auto *entry = module->getFunction("main");
  auto *i32 = Type::getInt32Ty(*context);
  auto *signature = FunctionType::get(i32, {i32, PointerType::getUnqual(*context)}, false);
  if (!entry || entry->isDeclaration() || entry->getFunctionType() != signature ||
      entry->getCallingConv() != CallingConv::C || !entry->hasExternalLinkage()) {
    errs() << path << ": expected a definition of i32 @main(i32, ptr)\n";
    return 1;
  }
  auto &scope = check(jit.createJITDylib("case-" + std::to_string(index)));
  // Search the case (including lazy archives) before standalone I/O.
  // Nested execution must use the callbacks owned by the case's runtime.
  scope.addToLinkOrder(jit.getMainJITDylib());
  SymbolMap host;
  if (module->getFunction("stag2_checkpoint")) {
    if (!offsets) {
      errs() << "expect tests require --offsets\n";
      return 1;
    }
    host[jit.mangleAndIntern("stag2_checkpoint")] =
        ExecutorSymbolDef(ExecutorAddr::fromPtr(&checkpoint), JITSymbolFlags::Exported);
  }
  check(scope.define(absoluteSymbols(std::move(host))));
  for (const auto &input : inputs.generators) {
    if (input.kind == Generator::Archive)
      scope.addGenerator(check(StaticLibraryDefinitionGenerator::Load(
          jit.getObjLinkingLayer(), input.path)));
    else
      scope.addGenerator(check(DynamicLibrarySearchGenerator::Load(
          input.path, jit.getDataLayout().getGlobalPrefix())));
  }
  for (auto object : inputs.objects)
    check(jit.addObjectFile(scope, check(errorOrToExpected(MemoryBuffer::getFile(object)))));
  // Both kinds of C bitcode have already been optimised by Clang.
  if (inputs.runtimeBitcode) {
    auto ctx = std::make_unique<LLVMContext>();
    auto input = loadModule(inputs.runtimeBitcode, *ctx, ModuleUse::Runtime);
    if (!input) return 1;
    check(jit.addIRModule(scope, ThreadSafeModule(std::move(input), std::move(ctx))));
  }
  if (!inputs.bitcode.empty()) {
    const Triple jitTriple = jit.getTargetTriple();
    const DataLayout &jitDL = jit.getDataLayout();
    if (inputs.level != OptimizationLevel::O0) {
      std::vector<std::pair<const char *, std::unique_ptr<Module>>> userModules;
      userModules.reserve(inputs.bitcode.size());
      for (auto file : inputs.bitcode) {
        auto input = loadModule(file, *context, use);
        if (!input) return 1;
        userModules.emplace_back(file, std::move(input));
      }
      if (!linkUserBitcode(*module, userModules, &jitTriple, &jitDL))
        return 1;
    } else {
      struct LoadedBitcode {
        const char *path;
        std::unique_ptr<LLVMContext> ctx;
        std::unique_ptr<Module> mod;
      };
      std::vector<LoadedBitcode> loaded;
      std::vector<std::pair<const char *, const Module *>> views;
      loaded.reserve(inputs.bitcode.size());
      views.reserve(inputs.bitcode.size());
      for (auto file : inputs.bitcode) {
        auto ctx = std::make_unique<LLVMContext>();
        auto input = loadModule(file, *ctx, use);
        if (!input) return 1;
        views.emplace_back(file, input.get());
        loaded.push_back({file, std::move(ctx), std::move(input)});
      }
      if (!validateUserBitcode(*module, views, &jitTriple, &jitDL))
        return 1;
      for (auto &item : loaded)
        check(jit.addIRModule(scope, ThreadSafeModule(std::move(item.mod), std::move(item.ctx))));
    }
  }
  inputs.optimise(*module);
  if (inputs.level != OptimizationLevel::O0 && verifyModule(*module, &errs())) return 1;
  check(jit.addIRModule(scope, ThreadSafeModule(std::move(module), std::move(context))));
  auto mainFn = check(jit.lookup(scope, "main")).toPtr<int(int, char **)>();
  check(jit.initialize(scope));
  auto compile = micros(start);
  char *args[] = {path, nullptr};
  start = Clock::now();
  int result = guestArgv ? mainFn(guestArgc, guestArgv) : mainFn(1, args);
  check(jit.deinitialize(scope));
  if (std::fflush(stdout) != 0 || std::ferror(stdout)) {
    errs() << path << ": guest stdout write failed\n";
    result = 1;
  }
  auto execute = micros(start);
  check(jit.getExecutionSession().removeJITDylib(scope));
  if (quiet) return result;
  *events << "case " << index << " compile_us " << compile << " run_us " << execute
         << " status " << result;
  if (offsets) {
    auto end = stdoutOffset();
    if (end < 0) {
      errs() << path << ": cannot read guest stdout offset\n";
      return 1;
    }
    *events << " stdout_end " << end;
  }
  *events << "\n";
  return result;
}

int main(int argc, char **argv) {
  auto usage = []() {
    errs() << "usage: stag-jit --link-bitcode OUTPUT.bc PROGRAM.ll BITCODE...\n       stag-jit --exec [INPUT...] [--runtime-bitcode FILE] PROGRAM.ll [ARG...]\n       stag-jit [INPUT...] [--offsets [--events FILE] | --quiet] (--no-runtime | --runtime-bitcode FILE | RUNTIME.a) PROGRAM.ll... (offsets require seekable stdout)\nINPUT is -O0..-O3, --bitcode FILE, --object FILE, --archive FILE or --library FILE\n";
    return 1;
  };
  if (argc >= 2 && StringRef(argv[1]) == "--link-bitcode") {
    if (argc < 5) return usage();
    return linkBitcodeCommand(argc, argv);
  }
  // Single executable mode owns this process, including stdin and exit().
  const bool exec = argc >= 3 && StringRef(argv[1]) == "--exec";
  bool quiet = false;
  bool offsets = false;
  bool no_runtime = false;
  int argi = exec ? 2 : 1;
  Inputs inputs;
  bool haveLevel = false;
  const char *eventPath = nullptr;
  while (argi < argc) {
    StringRef arg(argv[argi]);
    if (arg.starts_with("-O")) {
      if (haveLevel) return usage();
      haveLevel = true;
      if (arg == "-O1") inputs.level = OptimizationLevel::O1;
      else if (arg == "-O2") inputs.level = OptimizationLevel::O2;
      else if (arg == "-O3") inputs.level = OptimizationLevel::O3;
      else if (arg != "-O0") return usage();
    } else if (arg == "--runtime-bitcode") {
      if (inputs.runtimeBitcode || no_runtime || ++argi >= argc) return usage();
      inputs.runtimeBitcode = argv[argi];
    } else if (arg == "--bitcode" || arg == "--object" || arg == "--archive" || arg == "--library") {
      if (++argi >= argc) return usage();
      if (arg == "--bitcode") inputs.bitcode.push_back(argv[argi]);
      else if (arg == "--object") inputs.objects.push_back(argv[argi]);
      else inputs.generators.push_back({
          arg == "--archive" ? Generator::Archive : Generator::Library, argv[argi]});
    } else if (exec && arg.starts_with("--")) {
      return usage();
    } else if (exec) {
      break;
    } else if (arg == "--events") {
      if (eventPath || ++argi >= argc) return usage();
      eventPath = argv[argi];
    } else if (arg == "--offsets") {
      if (offsets || quiet) return usage();
      offsets = true;
    } else if (arg == "--quiet") {
      if (offsets || quiet) return usage();
      quiet = true;
    } else if (arg == "--no-runtime") {
      if (no_runtime || inputs.runtimeBitcode) return usage();
      no_runtime = true;
    } else if (arg.starts_with("--")) {
      return usage();
    } else {
      break;
    }
    ++argi;
  }
  if (eventPath && !offsets) return usage();
  if (!exec && !no_runtime && !inputs.runtimeBitcode) {
    if (argi >= argc) return usage();
    inputs.generators.push_back({Generator::Archive, argv[argi++]});
  }
  if (argi >= argc || (offsets && stdoutOffset() < 0))
    return usage();
  std::unique_ptr<raw_fd_ostream> eventFile;
  if (eventPath) {
    std::error_code ec;
    eventFile = std::make_unique<raw_fd_ostream>(eventPath, ec);
    if (ec) {
      errs() << eventPath << ": " << ec.message() << "\n";
      return 1;
    }
    events = eventFile.get();
  }
  if (InitializeNativeTarget() || InitializeNativeTargetAsmPrinter() || InitializeNativeTargetAsmParser())
    return 1;
#ifdef _WIN32
  std::string jitPid = std::to_string(GetCurrentProcessId());
  if (_putenv_s("STAG_JIT_PID", jitPid.c_str()) != 0) {
    errs() << "stag-jit: failed to set STAG_JIT_PID\n";
    return 1;
  }
#else
  std::string jitPid = std::to_string(getpid());
  if (setenv("STAG_JIT_PID", jitPid.c_str(), 1) != 0) {
    errs() << "stag-jit: failed to set STAG_JIT_PID: " << strerror(errno) << "\n";
    return 1;
  }
#endif
  ExitOnError check("stag-jit: ");
  auto jit = check(stag_orc_common::createLLJIT(
      inputs.level, inputs.level != OptimizationLevel::O0 ? &inputs.jtmb : nullptr));
  SymbolMap fallback;
  stag_orc_common::exposeHostCallbacks(*jit, fallback);
  check(jit->getMainJITDylib().define(absoluteSymbols(std::move(fallback))));
  if (exec)
    return run(*jit, inputs, argv[argi], 0, false, true, argc - argi, argv + argi);
  for (int i = argi; i < argc; ++i)
    if (int status = run(*jit, inputs, argv[i], i - argi, offsets, quiet))
      return status;
  return 0;
}
