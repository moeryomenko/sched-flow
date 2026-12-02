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

struct range_value {
  std::uint32_t literal{};
  llvm::StringRef parameter;
};

struct access {
  std::uint32_t resource{};
  range_value offset;
  range_value length;
  std::uint32_t minimum_length{1};
  bool writes{};
  bool transfers{};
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
  std::vector<llvm::StringRef> range_parameters;
  std::vector<task> tasks;
  std::vector<edge> edges;
  std::vector<kernel> kernels;
};

std::optional<plan> analyze(clang::ASTContext &context,
                            llvm::json::Object const &runtime);

} // namespace sched_flow::compiler
