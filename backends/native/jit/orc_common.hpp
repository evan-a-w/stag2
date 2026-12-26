#pragma once
#ifndef STAG_ORC_NO_DEFAULT_CREATE
#include "host.h"
#endif
#include <llvm/ExecutionEngine/Orc/CompileUtils.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/Module.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Target/TargetMachine.h>
#include <memory>
#include <optional>

namespace stag_orc_common {

inline llvm::CodeGenOptLevel codeGenOptLevel(llvm::OptimizationLevel level) {
  static constexpr llvm::CodeGenOptLevel levels[] = {
      llvm::CodeGenOptLevel::None, llvm::CodeGenOptLevel::Less,
      llvm::CodeGenOptLevel::Default, llvm::CodeGenOptLevel::Aggressive};
  return levels[level.getSpeedupLevel()];
}

#ifndef STAG_ORC_NO_DEFAULT_CREATE
inline void exposeHostCallbacks(llvm::orc::LLJIT &jit, llvm::orc::SymbolMap &symbols) {
  auto expose = [&](const char *name, auto fn) {
    symbols[jit.mangleAndIntern(name)] = llvm::orc::ExecutorSymbolDef(
        llvm::orc::ExecutorAddr::fromPtr(fn), llvm::JITSymbolFlags::Exported);
  };
  expose("stag_input", &stag_input);
  expose("stag_output", &stag_output);
  expose("stag_write_file", &stag_write_file);
}
#endif

// All LLJIT calls are serialised (single-threaded in worker.cpp, mutex-guarded
// in stag_orc.cpp), so TMOwningSimpleCompiler is safe and avoids per-compile
// TargetMachine churn. Pass configuredOut to capture the LLJIT-configured
// JITTargetMachineBuilder for PassBuilder optimisation on separate TargetMachines.
inline llvm::Expected<std::unique_ptr<llvm::orc::LLJIT>> createLLJIT(
    llvm::OptimizationLevel level,
    std::optional<llvm::orc::JITTargetMachineBuilder> *configuredOut = nullptr) {
  auto target = llvm::orc::JITTargetMachineBuilder::detectHost();
  if (!target) return target.takeError();
  target->setCodeGenOptLevel(codeGenOptLevel(level));
  llvm::orc::LLJITBuilder builder;
  builder.setJITTargetMachineBuilder(std::move(*target));
  if (configuredOut) {
    builder.setCompileFunctionCreator(
        [configuredOut](llvm::orc::JITTargetMachineBuilder configured)
            -> llvm::Expected<std::unique_ptr<llvm::orc::IRCompileLayer::IRCompiler>> {
          *configuredOut = configured;
          auto machine = configured.createTargetMachine();
          if (!machine) return machine.takeError();
          return std::make_unique<llvm::orc::TMOwningSimpleCompiler>(std::move(*machine));
        });
  }
  return builder.create();
}

inline void optimiseModule(llvm::Module &module, llvm::TargetMachine *machine,
                           llvm::OptimizationLevel level) {
  if (!machine || level == llvm::OptimizationLevel::O0) return;
  if (module.getDataLayout().isDefault())
    module.setDataLayout(machine->createDataLayout());
  if (module.getTargetTriple().empty())
    module.setTargetTriple(machine->getTargetTriple());
  llvm::LoopAnalysisManager loops;
  llvm::FunctionAnalysisManager functions;
  llvm::CGSCCAnalysisManager scc;
  llvm::ModuleAnalysisManager modules;
  llvm::PassBuilder builder(machine);
  builder.registerModuleAnalyses(modules);
  builder.registerCGSCCAnalyses(scc);
  builder.registerFunctionAnalyses(functions);
  builder.registerLoopAnalyses(loops);
  builder.crossRegisterProxies(loops, functions, scc, modules);
  builder.buildPerModuleDefaultPipeline(level).run(module, modules);
}

} // namespace stag_orc_common
