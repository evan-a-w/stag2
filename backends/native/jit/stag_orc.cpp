// Persistent multi-module LLVM 21 ORC LLJIT session for in-process Stag hosts.
#ifdef __cpp_exceptions
#error "stag_orc.cpp must be compiled with -fno-exceptions"
#endif

#include "stag_orc.h"
#ifndef STAG_ORC_NO_DEFAULT_CREATE
#include "host.h"
#endif
#include "orc_common.hpp"
#include "stag_rt_symbols.h"

#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>

#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace llvm;
using namespace llvm::orc;

struct stag_orc {
  int default_opt_level = 0;
  OptimizationLevel level = OptimizationLevel::O0;
  std::optional<JITTargetMachineBuilder> jtmb;
  std::unique_ptr<LLJIT> jit;
  JITDylib *runtime_jd = nullptr;
  JITDylib *host_jd = nullptr;
  std::mutex mu;
  void *owner = nullptr;
  std::unordered_map<std::string, void *> runtime_symbols;
  std::unordered_map<std::string, void *> host_symbols;
  std::unordered_map<std::string, JITDylib *> modules;
  std::unordered_set<std::string> reserved_names;
  std::unordered_set<void *> claimed_bind_addrs;
  std::vector<JITDylib *> module_order;
};

static void clear_error(char **err_out) {
  if (err_out) *err_out = nullptr;
}

static void set_error(char **err_out, const std::string &msg) {
  if (!err_out) return;
  char *copy = static_cast<char *>(std::malloc(msg.size() + 1));
  if (copy) std::memcpy(copy, msg.c_str(), msg.size() + 1);
  *err_out = copy;
}

static std::string take_error_string(Error err) {
  std::string msg;
  raw_string_ostream os(msg);
  os << err;
  consumeError(std::move(err));
  return msg;
}

static bool init_native_target_once() {
  static std::once_flag once;
  static bool ok = false;
  std::call_once(once, []() {
    ok = !InitializeNativeTarget() && !InitializeNativeTargetAsmPrinter() &&
         !InitializeNativeTargetAsmParser();
  });
  return ok;
}

stag_orc_t *stag_orc_create_with_symbols(int opt_level,
                                         const stag_rt_symbol_t *rt_syms,
                                         size_t rt_count,
                                         const stag_rt_symbol_t *host_syms,
                                         size_t host_count,
                                         char **err_out) {
  clear_error(err_out);
  if (opt_level < 0 || opt_level > 3) {
    set_error(err_out, "stag_orc_create: opt_level must be in 0..3");
    return nullptr;
  }
  if ((rt_count > 0 && !rt_syms) || (host_count > 0 && !host_syms)) {
    set_error(err_out, "stag_orc_create: invalid symbol table");
    return nullptr;
  }
  if (!init_native_target_once()) {
    set_error(err_out, "stag_orc_create: failed to initialise LLVM native target");
    return nullptr;
  }

  auto orc = std::make_unique<stag_orc>();
  const OptimizationLevel opt_levels[] = {
      OptimizationLevel::O0, OptimizationLevel::O1,
      OptimizationLevel::O2, OptimizationLevel::O3};
  orc->default_opt_level = opt_level;
  orc->level = opt_levels[opt_level];

  auto jit = stag_orc_common::createLLJIT(orc->level, &orc->jtmb);
  if (!jit) {
    set_error(err_out, "stag_orc_create: " + take_error_string(jit.takeError()));
    return nullptr;
  }
  orc->jit = std::move(*jit);

  auto runtime_jd = orc->jit->createJITDylib("__stag_rt__");
  if (!runtime_jd) {
    set_error(err_out, "stag_orc_create: " + take_error_string(runtime_jd.takeError()));
    return nullptr;
  }
  orc->runtime_jd = &*runtime_jd;

  auto host_jd = orc->jit->createJITDylib("__stag_host__");
  if (!host_jd) {
    set_error(err_out, "stag_orc_create: " + take_error_string(host_jd.takeError()));
    return nullptr;
  }
  orc->host_jd = &*host_jd;

  SymbolMap symbols;
  auto add_table = [&](const stag_rt_symbol_t *table, size_t count) -> bool {
    for (size_t i = 0; i < count; ++i) {
      if (!table[i].name || !*table[i].name || !table[i].addr) {
        set_error(err_out, "stag_orc_create: null symbol entry");
        return false;
      }
      void *addr = reinterpret_cast<void *>(table[i].addr);
      auto mangled = orc->jit->mangleAndIntern(table[i].name);
      auto mangled_str = std::string(*mangled);
      auto existing_sym = symbols.find(mangled);
      if (existing_sym != symbols.end() &&
          existing_sym->second.getAddress() != ExecutorAddr::fromPtr(addr)) {
        set_error(err_out,
                  std::string("stag_orc_create: conflicting duplicate symbol ") +
                      table[i].name);
        return false;
      }
      auto existing_raw = orc->runtime_symbols.find(table[i].name);
      if (existing_raw != orc->runtime_symbols.end() &&
          existing_raw->second != addr) {
        set_error(err_out,
                  std::string("stag_orc_create: conflicting duplicate symbol ") +
                      table[i].name);
        return false;
      }
      auto existing_mangled = orc->runtime_symbols.find(mangled_str);
      if (existing_mangled != orc->runtime_symbols.end() &&
          existing_mangled->second != addr) {
        set_error(err_out,
                  std::string("stag_orc_create: conflicting duplicate symbol ") +
                      table[i].name);
        return false;
      }
      symbols[mangled] = ExecutorSymbolDef(
          ExecutorAddr::fromPtr(addr), JITSymbolFlags::Exported);
      orc->runtime_symbols.emplace(table[i].name, addr);
      orc->runtime_symbols.emplace(std::move(mangled_str), addr);
    }
    return true;
  };
  if (!add_table(rt_syms, rt_count) || !add_table(host_syms, host_count)) {
    return nullptr;
  }

  if (auto err = orc->runtime_jd->define(absoluteSymbols(std::move(symbols)))) {
    set_error(err_out, "stag_orc_create: " + take_error_string(std::move(err)));
    return nullptr;
  }

  return orc.release();
}

#ifndef STAG_ORC_NO_DEFAULT_CREATE
stag_orc_t *stag_orc_create(int opt_level, char **err_out) {
  size_t rt_count = 0;
  const stag_rt_symbol_t *rt_syms = stag_rt_exported_symbols(&rt_count);
  const stag_rt_symbol_t host_syms[] = {
      {"stag_input", reinterpret_cast<void (*)()>(stag_input)},
      {"stag_output", reinterpret_cast<void (*)()>(stag_output)},
      {"stag_write_file", reinterpret_cast<void (*)()>(stag_write_file)},
  };
  return stag_orc_create_with_symbols(opt_level, rt_syms, rt_count,
                                      host_syms, 3, err_out);
}
#endif

int stag_orc_load_ir_opt(stag_orc_t *orc, const char *module_name,
                         const char *ir_text, size_t ir_len,
                         int opt_level, char **err_out) {
  clear_error(err_out);
  if (!orc || !module_name || !*module_name || (!ir_text && ir_len > 0)) {
    set_error(err_out, "stag_orc_load_ir: invalid arguments");
    return -1;
  }
  if (opt_level < 0 || opt_level > 3) {
    set_error(err_out, "stag_orc_load_ir_opt: opt_level must be in 0..3");
    return -1;
  }
  const OptimizationLevel opt_levels[] = {
      OptimizationLevel::O0, OptimizationLevel::O1,
      OptimizationLevel::O2, OptimizationLevel::O3};
  const OptimizationLevel level = opt_levels[opt_level];
  std::string name(module_name);

  std::lock_guard<std::mutex> lock(orc->mu);
  if (orc->modules.find(name) != orc->modules.end()) {
    set_error(err_out, "stag_orc_load_ir: duplicate module name: " + name);
    return -1;
  }

  auto ctx = std::make_unique<LLVMContext>();
  SMDiagnostic diag;
  // getMemBufferCopy always NUL-terminates the buffer as required by LLLexer.
  auto buf = MemoryBuffer::getMemBufferCopy(
      StringRef(ir_text ? ir_text : "", ir_len), name);
  auto mod = parseIR(*buf, diag, *ctx);
  if (!mod) {
    std::string msg;
    raw_string_ostream os(msg);
    diag.print("stag-orc", os);
    set_error(err_out, msg);
    return -1;
  }

  {
    std::string verify_err;
    raw_string_ostream os(verify_err);
    if (verifyModule(*mod, &os)) {
      set_error(err_out, "stag_orc_load_ir: invalid IR: " + verify_err);
      return -1;
    }
  }

  if (level != OptimizationLevel::O0 && orc->jtmb) {
    auto builder = *orc->jtmb;
    builder.setCodeGenOptLevel(stag_orc_common::codeGenOptLevel(level));
    auto machine = builder.createTargetMachine();
    if (!machine) {
      set_error(err_out, "stag_orc_load_ir: " + take_error_string(machine.takeError()));
      return -1;
    }
    stag_orc_common::optimiseModule(*mod, machine->get(), level);
    std::string verify_err;
    raw_string_ostream os(verify_err);
    if (verifyModule(*mod, &os)) {
      set_error(err_out, "stag_orc_load_ir: invalid optimised IR: " + verify_err);
      return -1;
    }
  }

  auto jd_or_err = orc->jit->createJITDylib("stag.mod." + name);
  if (!jd_or_err) {
    set_error(err_out, "stag_orc_load_ir: " + take_error_string(jd_or_err.takeError()));
    return -1;
  }
  JITDylib &jd = *jd_or_err;
  // Place __stag_rt__ then __stag_host__ ahead of LLJIT's default link order
  // (Platform / ProcessSymbols) so authoritative runtime exports and
  // registered interop/host symbols cannot be shadowed by host dlsym, while
  // libc symbols still resolve via ProcessSymbols.
  JITDylibSearchOrder order;
  order.emplace_back(orc->runtime_jd, JITDylibLookupFlags::MatchExportedSymbolsOnly);
  order.emplace_back(orc->host_jd, JITDylibLookupFlags::MatchExportedSymbolsOnly);
  for (const auto &entry : orc->jit->defaultLinkOrder())
    order.push_back(entry);
  jd.setLinkOrder(std::move(order));

  if (auto err = orc->jit->addIRModule(jd, ThreadSafeModule(std::move(mod), std::move(ctx)))) {
    consumeError(orc->jit->getExecutionSession().removeJITDylib(jd));
    set_error(err_out, "stag_orc_load_ir: " + take_error_string(std::move(err)));
    return -1;
  }

  if (auto err = orc->jit->initialize(jd)) {
    consumeError(orc->jit->getExecutionSession().removeJITDylib(jd));
    set_error(err_out, "stag_orc_load_ir: " + take_error_string(std::move(err)));
    return -1;
  }

  orc->modules.emplace(std::move(name), &jd);
  orc->module_order.push_back(&jd);
  return 0;
}

int stag_orc_load_ir(stag_orc_t *orc, const char *module_name,
                     const char *ir_text, size_t ir_len, char **err_out) {
  if (!orc) {
    clear_error(err_out);
    set_error(err_out, "stag_orc_load_ir: invalid arguments");
    return -1;
  }
  return stag_orc_load_ir_opt(orc, module_name, ir_text, ir_len,
                              orc->default_opt_level, err_out);
}

void *stag_orc_lookup(stag_orc_t *orc, const char *module_name,
                      const char *symbol, char **err_out) {
  clear_error(err_out);
  if (!orc || !module_name || !*module_name || !symbol || !*symbol) {
    set_error(err_out, "stag_orc_lookup: invalid arguments");
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(orc->mu);
  auto it = orc->modules.find(module_name);
  if (it == orc->modules.end()) {
    set_error(err_out, std::string("stag_orc_lookup: unknown module: ") + module_name);
    return nullptr;
  }
  auto &es = orc->jit->getExecutionSession();
  auto sym = es.lookup(
      makeJITDylibSearchOrder({it->second}, JITDylibLookupFlags::MatchExportedSymbolsOnly),
      orc->jit->mangleAndIntern(symbol));
  if (!sym) {
    set_error(err_out, "stag_orc_lookup: " + take_error_string(sym.takeError()));
    return nullptr;
  }
  return sym->getAddress().toPtr<void *>();
}

int stag_orc_define_symbol(stag_orc_t *orc, const char *name,
                           void *addr, char **err_out) {
  clear_error(err_out);
  if (!orc || !name || !*name || !addr) {
    set_error(err_out, "stag_orc_define_symbol: invalid arguments");
    return -1;
  }
  std::lock_guard<std::mutex> lock(orc->mu);
  std::string key(name);
  auto mangled = orc->jit->mangleAndIntern(key);
  if (orc->runtime_symbols.find(key) != orc->runtime_symbols.end() ||
      orc->runtime_symbols.find(std::string(*mangled)) != orc->runtime_symbols.end()) {
    set_error(err_out, "stag_orc_define_symbol: cannot shadow runtime symbol: " + key);
    return -1;
  }
  auto it = orc->host_symbols.find(key);
  if (it != orc->host_symbols.end()) {
    if (it->second == addr) return 0;
    set_error(err_out, "stag_orc_define_symbol: conflicting definition for symbol: " + key);
    return -1;
  }
  SymbolMap symbols;
  symbols[mangled] = ExecutorSymbolDef(
      ExecutorAddr::fromPtr(addr), JITSymbolFlags::Exported);
  if (auto err = orc->host_jd->define(absoluteSymbols(std::move(symbols)))) {
    set_error(err_out, "stag_orc_define_symbol: " + take_error_string(std::move(err)));
    return -1;
  }
  orc->host_symbols.emplace(std::move(key), addr);
  return 0;
}

int stag_orc_claim_owner(stag_orc_t *orc, void *owner) {
  if (!orc || !owner) return -1;
  std::lock_guard<std::mutex> lock(orc->mu);
  if (orc->owner != nullptr) return -1;
  orc->owner = owner;
  return 0;
}

int stag_orc_release_owner(stag_orc_t *orc, void *owner) {
  if (!orc || !owner) return -1;
  std::lock_guard<std::mutex> lock(orc->mu);
  if (orc->owner != owner) return -1;
  orc->owner = nullptr;
  return 0;
}

int stag_orc_claim_bind_addr(stag_orc_t *orc, void *bind_addr) {
  if (!orc || !bind_addr) return -1;
  std::lock_guard<std::mutex> lock(orc->mu);
  auto res = orc->claimed_bind_addrs.insert(bind_addr);
  return res.second ? 0 : -1;
}

int stag_orc_reserve_module_name(stag_orc_t *orc, const char *module_name) {
  if (!orc || !module_name || !*module_name) return -1;
  std::lock_guard<std::mutex> lock(orc->mu);
  std::string key(module_name);
  if (orc->modules.find(key) != orc->modules.end() ||
      orc->reserved_names.find(key) != orc->reserved_names.end()) {
    return -1;
  }
  orc->reserved_names.insert(std::move(key));
  return 0;
}

void stag_orc_destroy(stag_orc_t *orc) {
  if (!orc) return;
  for (auto it = orc->module_order.rbegin(); it != orc->module_order.rend(); ++it)
    consumeError(orc->jit->deinitialize(**it));
  delete orc;
}
