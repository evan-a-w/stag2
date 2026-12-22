// Batch host for trusted, terminating Stag programs. Each module and its
// runtime live in their own ORC symbol table and are unloaded together.
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <chrono>
#include <cstdio>
#include <unistd.h>

using namespace llvm;
using namespace llvm::orc;
using Clock = std::chrono::steady_clock;

static void checkpoint(int64_t marker) {
  // Position includes buffered writes. Only metadata goes to stderr.
  const auto offset = ftello(stdout);
  errs() << "checkpoint " << marker << " " << offset << "\n";
}

static auto micros(Clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
}

static int run(LLJIT &jit, const char *archive, char *path, unsigned index, bool offsets, bool quiet) {
  auto start = Clock::now();
  ExitOnError check(std::string(path) + ": ");
  auto context = std::make_unique<LLVMContext>();
  SMDiagnostic diagnostic;
  auto module = parseIRFile(path, diagnostic, *context);
  if (!module) {
    diagnostic.print("stag-jit", errs());
    return 1;
  }
  if (verifyModule(*module, &errs()))
    return 1;
  // The differential harness registers process-wide exit callbacks whose
  // lifetime exceeds this module. It requires the executable runner.
  for (const char *symbol : {"stag_test_init", "atexit", "at_quick_exit", "stag_exit", "stag_jit_run"}) {
    if (auto *fn = module->getFunction(symbol); fn && !fn->use_empty()) {
      errs() << path << ": " << symbol << " requires an isolated executable\n";
      return 1;
    }
  }
  auto *entry = module->getFunction("main");
  auto *i32 = Type::getInt32Ty(*context);
  auto *signature = FunctionType::get(i32, {i32, PointerType::getUnqual(*context)}, false);
  if (!entry || entry->isDeclaration() || entry->getFunctionType() != signature ||
      entry->getCallingConv() != CallingConv::C || !entry->hasExternalLinkage()) {
    errs() << path << ": expected a definition of i32 @main(i32, ptr)\n";
    return 1;
  }
  auto &scope = check(jit.createJITDylib("case-" + std::to_string(index)));
  if (module->getFunction("stag2_checkpoint")) {
    if (!offsets) {
      errs() << "expect tests require --offsets\n";
      return 1;
    }
    SymbolMap host;
    host[jit.mangleAndIntern("stag2_checkpoint")] =
        ExecutorSymbolDef(ExecutorAddr::fromPtr(&checkpoint), JITSymbolFlags::Exported);
    check(scope.define(absoluteSymbols(std::move(host))));
  }
  if (archive)
    scope.addGenerator(check(StaticLibraryDefinitionGenerator::Load(jit.getObjLinkingLayer(), archive)));
  check(jit.addIRModule(scope, ThreadSafeModule(std::move(module), std::move(context))));
  auto mainFn = check(jit.lookup(scope, "main")).toPtr<int(int, char **)>();
  check(jit.initialize(scope));
  auto compile = micros(start);
  char *args[] = {path, nullptr};
  start = Clock::now();
  int result = mainFn(1, args);
  if (std::fflush(stdout) != 0 || std::ferror(stdout)) {
    errs() << path << ": guest stdout write failed\n";
    return 1;
  }
  auto execute = micros(start);
  check(jit.deinitialize(scope));
  check(jit.getExecutionSession().removeJITDylib(scope));
  if (quiet) return result;
  errs() << "case " << index << " compile_us " << compile << " run_us " << execute
         << " status " << result;
  if (offsets) {
    auto end = lseek(STDOUT_FILENO, 0, SEEK_CUR);
    if (end < 0) {
      errs() << ": cannot read guest stdout offset\n";
      return 1;
    }
    errs() << " stdout_end " << end;
  }
  errs() << "\n";
  return result;
}

int main(int argc, char **argv) {
  auto usage = []() {
    errs() << "usage: stag-jit [--offsets | --quiet] (--no-runtime | RUNTIME.a) PROGRAM.ll... (offsets require seekable stdout)\n";
    return 1;
  };
  bool quiet = false;
  bool offsets = false;
  bool no_runtime = false;
  int argi = 1;
  while (argi < argc) {
    StringRef arg(argv[argi]);
    if (arg == "--offsets") {
      if (offsets || quiet) return usage();
      offsets = true;
    } else if (arg == "--quiet") {
      if (offsets || quiet) return usage();
      quiet = true;
      ++argi;
    } else if (arg == "--no-runtime") {
      if (no_runtime) return usage();
      no_runtime = true;
      ++argi;
    } else if (arg.starts_with("--")) {
      return usage();
    } else {
      break;
    }
  }
  const char *archive = nullptr;
  if (!no_runtime) {
    if (argi >= argc) return usage();
    archive = argv[argi++];
  }
  if (argi >= argc || (offsets && lseek(STDOUT_FILENO, 0, SEEK_CUR) < 0))
    return usage();
  if (InitializeNativeTarget() || InitializeNativeTargetAsmPrinter() || InitializeNativeTargetAsmParser())
    return 1;
  ExitOnError check("stag-jit: ");
  auto target = check(JITTargetMachineBuilder::detectHost());
  target.setCodeGenOptLevel(CodeGenOptLevel::None);
  auto jit = check(LLJITBuilder().setJITTargetMachineBuilder(std::move(target)).create());
  for (int i = argi; i < argc; ++i)
    if (int status = run(*jit, archive, argv[i], i - argi, offsets, quiet))
      return status;
  return 0;
}
