#include "analysis.hpp"

#include <clang/Basic/TargetInfo.h>
#include <clang/Basic/Version.h>
#include <clang/Frontend/ASTUnit.h>
#include <clang/Tooling/Tooling.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FileOutputBuffer.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <cstdlib>
#include <string>

namespace {

namespace json = llvm::json;
using llvm::StringRef;
using sched_flow::compiler::plan;

constexpr StringRef target = "x86_64-unknown-linux-gnu";
constexpr StringRef architecture = "x86-64";
constexpr StringRef abi = "x86-64 SysV / Itanium C++";
constexpr StringRef design_revision = "1.1";
constexpr StringRef optimization = "-O2";
constexpr StringRef contraction = "-ffp-contract=off";
constexpr int manifest_schema = 2;
constexpr int flow_schema = 2;
constexpr int kernel_schema = 1;
constexpr int cost_model = 1;

json::Value manifest_range(sched_flow::compiler::range_value bound) {
  if (bound.parameter.empty())
    return bound.literal;

  return bound.parameter;
}

std::string manifest(plan const &graph, llvm::MemoryBuffer const &source,
                     StringRef library_version,
                     clang::TargetInfo const &frontend_target) {
  json::Array tasks;

  for (auto const &node : graph.tasks) {
    json::Array accesses;
    for (auto const &region : node.accesses)
      accesses.push_back(json::Object{
          {"resource", region.resource},
          {"offset", manifest_range(region.offset)},
          {"length", manifest_range(region.length)},
          {"minimum_length", region.minimum_length},
          {"mode", region.writes ? "write" : "read"},
          {"ownership", region.transfers ? "transfer" : "borrow"}});

    tasks.push_back(json::Object{{"name", node.name},
                                 {"domain", node.domain},
                                 {"class_id", node.class_id},
                                 {"target_id", node.target},
                                 {"kind", node.kind},
                                 {"expansion_bound", 1},
                                 {"accesses", std::move(accesses)}});
  }

  json::Array edges;
  for (auto const &edge : graph.edges)
    edges.push_back(json::Object{
        {"from", edge.from}, {"to", edge.to}, {"policy", edge.policy}});

  json::Array kernels;
  for (auto const &item : graph.kernels)
    kernels.push_back(json::Object{{"name", item.name},
                                   {"kind", item.kind},
                                   {"isa", item.isa},
                                   {"numerical", item.numerical},
                                   {"stores", item.stores},
                                   {"probe_hops", item.hops},
                                   {"probe_rounds_per_segment", item.rounds},
                                   {"prefetch_next", item.prefetch}});

  llvm::SHA256 hash;
  hash.update(source.getBuffer());

  auto features = frontend_target.getTargetOpts().Features;
  std::ranges::sort(features);
  json::Value value = json::Object{
      {"schema_version", manifest_schema},
      {"flow_description_schema", flow_schema},
      {"kernel_manifest_schema", kernel_schema},
      {"cost_model_version", cost_model},
      {"runtime_library_version", library_version},
      {"runtime_design_revision", design_revision},
      {"analyzer", "sched-flow-compiler/2"},
      {"compiler", clang::getClangFullVersion()},
      {"source_sha256", llvm::toHex(hash.final(), /*LowerCase=*/true)},
      {"target", frontend_target.getTriple().str()},
      {"target_cpu", frontend_target.getTargetOpts().CPU},
      {"target_features", json::Array(features)},
      {"target_abi", abi},
      {"language", "c++23"},
      {"optimization_flags", json::Array{optimization, contraction}},
      {"evidence_level", "compiler_local"},
      {"empirical_cost", nullptr},
      {"flow", graph.name},
      {"range_parameters", json::Array(graph.range_parameters)},
      {"tasks", std::move(tasks)},
      {"edges", std::move(edges)},
      {"kernels", std::move(kernels)}};

  return llvm::formatv("{0:2}\n", value).str();
}

std::string cpp_range(sched_flow::compiler::range_value bound) {
  return bound.parameter.empty() ? std::to_string(bound.literal) + "u"
                                 : "values.value_" + bound.parameter.str();
}

void emit_accesses(llvm::raw_ostream &out,
                   sched_flow::compiler::task const &node) {
  out << "{{\n";

  for (auto const &region : node.accesses)
    out << "  {" << region.resource << ", " << cpp_range(region.offset) << ", "
        << cpp_range(region.length) << ", memory::access_mode::"
        << (region.writes ? "read_write" : "read_only")
        << ", flow::lease_ownership::"
        << (region.transfers ? "transfer" : "borrow") << "},\n";

  out << "}};\n";
}

void emit_nodes(llvm::raw_ostream &out, plan const &graph, StringRef storage) {
  out << "{{\n";

  for (auto const &node : graph.tasks)
    out << "  {{flow::domain::" << node.domain << ", " << node.class_id << ", "
        << node.target << "}, " << storage << "access_" << node.name
        << ", flow::stage_kind::" << node.kind << "},\n";

  out << "}};\n";
}

void emit_parameterized_description(llvm::raw_ostream &out, plan const &graph) {
  out << "struct range_parameters {\n";

  for (auto const name : graph.range_parameters)
    out << "  std::uint32_t value_" << name << "{};\n";

  out << "};\nstruct plan_storage {\n";

  for (auto const &node : graph.tasks)
    out << "  std::array<flow::access, " << node.accesses.size() << "> access_"
        << node.name << "{};\n";

  out << "  std::array<flow::node, " << graph.tasks.size()
      << "> nodes{};\n"
         "};\ninline auto describe(plan_storage &out, range_parameters const "
         "&values,\n"
         "    std::span<flow::binding const> bindings,\n"
         "    std::span<memory::reserve_request const> future) noexcept\n"
         "    -> std::expected<flow::description, flow::flow_error> {\n"
         "  constexpr auto max = std::numeric_limits<std::uint32_t>::max();\n";

  for (auto const &node : graph.tasks) {
    for (auto const &region : node.accesses) {
      if (region.offset.parameter.empty() && region.length.parameter.empty())
        continue;

      auto const length = cpp_range(region.length);

      out << "  if (";

      if (!region.length.parameter.empty())
        out << length << " < " << region.minimum_length << "u || ";

      out << cpp_range(region.offset) << " > max - " << length
          << ")\n    return "
             "std::unexpected(flow::flow_error::invalid_range);\n";
    }
  }

  for (auto const &node : graph.tasks) {
    out << "  out.access_" << node.name << " = ";

    emit_accesses(out, node);
  }

  out << "  out.nodes = ";

  emit_nodes(out, graph, "out.");

  out << "  return flow::description{out.nodes, edges, bindings, future};\n}\n";
}

std::string header(plan const &graph, StringRef metadata) {
  std::string result;
  llvm::raw_string_ostream out(result);

  llvm::SHA256 hash;
  hash.update(metadata);
  out << "// Generated by sched-flow-compiler; manifest SHA-256: "
      << llvm::toHex(hash.final(), /*LowerCase=*/true)
      << "\n#pragma once\n\n#include <array>\n#include <span>\n"
         "#include <sched-flow/flow.hpp>\n";

  auto const parameterized = !graph.range_parameters.empty();
  if (parameterized)
    out << "#include <cstdint>\n#include <expected>\n#include <limits>\n";

  if (!graph.kernels.empty())
    out << "#include <sched-flow/cpu.hpp>\n";

  out << "\nnamespace sched_flow_generated::recipe_" << graph.name << " {\n"
      << "namespace flow = ::sched_flow::flow;\n"
         "namespace memory = ::sched_flow::memory;\n";

  for (std::size_t id = 0; id < graph.tasks.size(); ++id) {
    auto const &node = graph.tasks[id];

    out << "inline constexpr flow::node_id node_" << node.name << " = " << id
        << ";\n";
    if (!parameterized) {
      out << "inline constexpr std::array<flow::access, "
          << node.accesses.size() << "> access_" << node.name;
      emit_accesses(out, node);
    }
  }

  if (!parameterized) {
    out << "inline constexpr std::array<flow::node, " << graph.tasks.size()
        << "> nodes";
    emit_nodes(out, graph, "");
  }

  out << "inline constexpr std::array<flow::edge, " << graph.edges.size()
      << "> edges{{\n";
  for (auto const &edge : graph.edges)
    out << "  {" << edge.from << ", " << edge.to
        << ", flow::dependency::" << edge.policy << "},\n";

  out << "}};\n";
  if (parameterized)
    emit_parameterized_description(out, graph);
  else
    out << "inline constexpr flow::description describe(\n"
           "    std::span<flow::binding const> bindings,\n"
           "    std::span<memory::reserve_request const> future) noexcept {\n"
           "  return {nodes, edges, bindings, future};\n}\n";

  if (!graph.kernels.empty())
    out << "namespace cpu = ::sched_flow::cpu;\n";

  for (auto const &item : graph.kernels)
    out << "inline constexpr cpu::kernel_manifest kernel_" << item.name
        << "{cpu::kernel_kind::" << item.kind
        << ", cpu::vector_isa::" << item.isa
        << ", cpu::numerical_mode::" << item.numerical
        << ", cpu::store_mode::" << item.stores << ", " << item.hops << ", "
        << item.rounds << ", " << (item.prefetch ? "true" : "false") << "};\n";

  out << "} // namespace sched_flow_generated::recipe_" << graph.name << '\n';

  return result;
}

bool artifact(StringRef path, std::string const &bytes, bool check) {
  if (check) {
    auto input = llvm::MemoryBuffer::getFile(path, /*IsText=*/false);
    if (input && (*input)->getBuffer() == bytes)
      return true;

    llvm::errs() << path << ": stale or incompatible compiler artifact\n";

    return false;
  }

  auto output = llvm::FileOutputBuffer::create(path, bytes.size());
  if (!output) {
    llvm::logAllUnhandledErrors(output.takeError(), llvm::errs());
    return false;
  }

  llvm::copy(bytes, (*output)->getBufferStart());
  if (auto error = (*output)->commit()) {
    llvm::logAllUnhandledErrors(std::move(error), llvm::errs());
    return false;
  }

  return true;
}

} // namespace

int main(int argc, char **argv) {
  StringRef command = argc == 5 ? argv[1] : "";
  if (command != "generate" && command != "check") {
    llvm::errs() << "usage: sched-flow-compiler (generate|check) RECIPE.cpp "
                    "RUNTIME_FEATURES.json OUTPUT_DIRECTORY\n";
    return EXIT_FAILURE;
  }

  auto features = llvm::MemoryBuffer::getFile(argv[3]);
  if (!features) {
    llvm::errs() << argv[3] << ": " << features.getError().message() << '\n';
    return EXIT_FAILURE;
  }
  auto parsed = json::parse((*features)->getBuffer());
  if (!parsed) {
    llvm::logAllUnhandledErrors(parsed.takeError(), llvm::errs());
    return EXIT_FAILURE;
  }
  auto const *runtime = parsed->getAsObject();
  auto const *modules =
      runtime ? runtime->getObject("partial_modules") : nullptr;
  auto const library_version =
      runtime ? runtime->getString("library_version") : std::nullopt;
  if (!modules || !modules->getObject("FLOW") ||
      runtime->getInteger("schema_version") != 1 ||
      runtime->getInteger("flow_description_schema") != flow_schema ||
      runtime->getInteger("kernel_manifest_schema") != kernel_schema ||
      runtime->getInteger("cost_model_version") != cost_model ||
      !library_version ||
      runtime->getString("design_revision") != design_revision) {
    llvm::errs() << argv[3] << ": incompatible runtime schema\n";
    return EXIT_FAILURE;
  }
  auto source = llvm::MemoryBuffer::getFile(argv[2], /*IsText=*/false);
  if (!source) {
    llvm::errs() << argv[2] << ": " << source.getError().message() << '\n';
    return EXIT_FAILURE;
  }
  auto const code = (*source)->getBuffer();
  if (code.contains('#') || code.contains("%:") || code.contains("_Pragma") ||
      code.contains('\\')) {
    llvm::errs() << argv[2]
                 << ": preprocessing directives and backslashes are outside "
                    "the recipe language\n";
    return EXIT_FAILURE;
  }

  // Compile a single in-memory C++23 translation unit with no host includes.
  auto ast = clang::tooling::buildASTFromCodeWithArgs(
      code,
      {"-x", "c++", "-std=c++23", "--target=" + target.str(),
       "-march=" + architecture.str(), "-nostdinc", optimization.str(),
       contraction.str(), "-pedantic-errors", "-Werror", "-Wdate-time"},
      "recipe.cpp", "clang", std::make_shared<clang::PCHContainerOperations>(),
      clang::tooling::getClangStripDependencyFileAdjuster(), {}, nullptr,
      llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>());
  if (!ast || ast->getDiagnostics().hasErrorOccurred())
    return EXIT_FAILURE;
  auto graph = sched_flow::compiler::analyze(ast->getASTContext(), *runtime);
  if (!graph)
    return EXIT_FAILURE;

  auto const json_bytes = manifest(*graph, **source, *library_version,
                                   ast->getASTContext().getTargetInfo());
  auto const header_bytes = header(*graph, json_bytes);

  llvm::SmallString<256> manifest_path(argv[4]);
  llvm::SmallString<256> header_path(argv[4]);

  llvm::sys::path::append(manifest_path, "manifest.json");

  llvm::sys::path::append(header_path, "plan.hpp");

  auto const check = command == "check";
  return artifact(manifest_path, json_bytes, check) &&
                 artifact(header_path, header_bytes, check)
             ? EXIT_SUCCESS
             : EXIT_FAILURE;
}
