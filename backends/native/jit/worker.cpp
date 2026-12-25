// Batch host for trusted, terminating Stag programs. Each module and its
// runtime live in their own ORC symbol table and are unloaded together.
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/CompileUtils.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Target/TargetMachine.h>
#include <vector>
#include <chrono>
#include <cstdio>
#include <unistd.h>
#include "host.h"

using namespace llvm;
using namespace llvm::orc;
using Clock = std::chrono::steady_clock;

static raw_ostream *events = &errs();

static void checkpoint(int64_t marker) {
  // Older modules use stdio. Current guests write directly to the descriptor.
  const auto offset = std::fflush(stdout) == 0 ? lseek(STDOUT_FILENO, 0, SEEK_CUR) : -1;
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
  std::unique_ptr<TargetMachine> machine;

  void optimise(Module &module) const {
    if (!machine) return;
    if (module.getDataLayout().isDefault())
      module.setDataLayout(machine->createDataLayout());
    if (module.getTargetTriple().empty())
      module.setTargetTriple(machine->getTargetTriple());
    LoopAnalysisManager loops;
    FunctionAnalysisManager functions;
    CGSCCAnalysisManager scc;
    ModuleAnalysisManager modules;
    PassBuilder builder(machine.get());
    builder.registerModuleAnalyses(modules);
    builder.registerCGSCCAnalyses(scc);
    builder.registerFunctionAnalyses(functions);
    builder.registerLoopAnalyses(loops);
    builder.crossRegisterProxies(loops, functions, scc, modules);
    builder.buildPerModuleDefaultPipeline(level).run(module, modules);
  }

  const char *runtimeBitcode = nullptr;
  std::vector<const char *> objects, bitcode;
  std::vector<Generator> generators;
};

// Trust is attached to one compiler-supplied input, never to the batch.
enum class ModuleUse { Batch, Runtime, Exec };

static std::unique_ptr<Module> loadModule(const char *path, LLVMContext &ctx, ModuleUse use) {
  SMDiagnostic diagnostic;
  auto module = parseIRFile(path, diagnostic, ctx);
  if (!module) {
    diagnostic.print("stag-jit", errs());
    return nullptr;
  }
  if (verifyModule(*module, &errs()))
    return nullptr;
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
  SymbolMap host;
  auto expose = [&](const char *name, auto fn) {
    host[jit.mangleAndIntern(name)] =
        ExecutorSymbolDef(ExecutorAddr::fromPtr(fn), JITSymbolFlags::Exported);
  };
  expose("stag_input", &stag_input);
  expose("stag_output", &stag_output);
  expose("stag_write_file", &stag_write_file);
  if (module->getFunction("stag2_checkpoint")) {
    if (!offsets) {
      errs() << "expect tests require --offsets\n";
      return 1;
    }
    expose("stag2_checkpoint", &checkpoint);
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
  auto addBitcode = [&](const char *file, ModuleUse role) {
    auto ctx = std::make_unique<LLVMContext>();
    auto input = loadModule(file, *ctx, role);
    if (!input) return false;
    check(jit.addIRModule(scope, ThreadSafeModule(std::move(input), std::move(ctx))));
    return true;
  };
  if (inputs.runtimeBitcode && !addBitcode(inputs.runtimeBitcode, ModuleUse::Runtime))
    return 1;
  for (auto file : inputs.bitcode)
    if (!addBitcode(file, use)) return 1;
  inputs.optimise(*module);
  if (inputs.machine && verifyModule(*module, &errs())) return 1;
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
    auto end = lseek(STDOUT_FILENO, 0, SEEK_CUR);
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
    errs() << "usage: stag-jit --exec [INPUT...] [--runtime-bitcode FILE] PROGRAM.ll [ARG...]\n       stag-jit [INPUT...] [--offsets [--events FILE] | --quiet] (--no-runtime | --runtime-bitcode FILE | RUNTIME.a) PROGRAM.ll... (offsets require seekable stdout)\nINPUT is -O0..-O3, --bitcode FILE, --object FILE, --archive FILE or --library FILE\n";
    return 1;
  };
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
  if (argi >= argc || (offsets && lseek(STDOUT_FILENO, 0, SEEK_CUR) < 0))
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
  ExitOnError check("stag-jit: ");
  auto target = check(JITTargetMachineBuilder::detectHost());
  const CodeGenOptLevel levels[] = {CodeGenOptLevel::None, CodeGenOptLevel::Less,
                                    CodeGenOptLevel::Default, CodeGenOptLevel::Aggressive};
  target.setCodeGenOptLevel(levels[inputs.level.getSpeedupLevel()]);
  LLJITBuilder builder;
  builder.setJITTargetMachineBuilder(std::move(target));
  // Use the same target machine after LLJIT has selected the linker's
  // relocation and code models. This worker compiles synchronously.
  if (inputs.level != OptimizationLevel::O0) {
    builder.setCompileFunctionCreator([&](JITTargetMachineBuilder configured)
        -> Expected<std::unique_ptr<IRCompileLayer::IRCompiler>> {
      auto machine = configured.createTargetMachine();
      if (!machine) return machine.takeError();
      inputs.machine = std::move(*machine);
      return std::make_unique<SimpleCompiler>(*inputs.machine);
    });
  }
  auto jit = check(builder.create());
  if (exec)
    return run(*jit, inputs, argv[argi], 0, false, true, argc - argi, argv + argi);
  for (int i = argi; i < argc; ++i)
    if (int status = run(*jit, inputs, argv[i], i - argi, offsets, quiet))
      return status;
  return 0;
}
