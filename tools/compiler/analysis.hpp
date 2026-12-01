#pragma once

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/JSON.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace clang {
class ASTContext;
}

namespace sched_flow::compiler {

struct access {
  std::uint32_t resource{};
  std::uint32_t offset{};
  std::uint32_t length{};
  bool writes{};
};

struct task {
  llvm::StringRef name;
  llvm::StringRef domain;
  std::uint32_t class_id{};
  std::uint32_t target{};
  llvm::StringRef kind;
  std::vector<access> accesses;
};

struct edge {
  std::size_t from{};
  std::size_t to{};
  llvm::StringRef policy;
};

struct kernel {
  llvm::StringRef name;
  llvm::StringRef kind;
  llvm::StringRef isa;
  llvm::StringRef numerical;
  llvm::StringRef stores;
  std::uint32_t hops{};
  std::uint32_t rounds{};
  bool prefetch{};
};

struct plan {
  llvm::StringRef name;
  std::vector<task> tasks;
  std::vector<edge> edges;
  std::vector<kernel> kernels;
};

std::optional<plan> analyze(clang::ASTContext &context,
                            llvm::json::Object const &runtime);

} // namespace sched_flow::compiler
