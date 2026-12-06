#include "analysis.hpp"
#include "manifest.hpp"

#include <clang/AST/ASTContext.h>
#include <clang/AST/Attr.h>
#include <clang/AST/Decl.h>
#include <clang/AST/Expr.h>
#include <clang/AST/StmtCXX.h>
#include <clang/Basic/SourceManager.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <limits>
#include <map>
#include <utility>

namespace sched_flow::compiler {
namespace {

using llvm::StringRef;

constexpr StringRef prefix = "sched-flow:";

struct prerequisite {
  std::size_t successor;
  StringRef name;
  StringRef policy;
  clang::SourceLocation location;
};

bool valid_name(StringRef value) {
  auto alpha = [](char c) {
    return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z');
  };

  return !value.empty() && alpha(value.front()) &&
         std::ranges::all_of(value.drop_front(), [&](char c) {
           return alpha(c) || ('0' <= c && c <= '9') || c == '_';
         });
}

bool decimal(StringRef value, std::uint32_t &out) {
  return !value.empty() &&
         value.find_first_not_of("0123456789") == value.npos &&
         !value.getAsInteger(10, out);
}

bool array_contains(llvm::json::Array const *array, StringRef value) {
  return array && std::ranges::any_of(*array, [&](auto const &element) {
           return element.getAsString() == value;
         });
}

bool ambiguous(access left, access right) {
  return (left.writes || right.writes) &&
         (left.resource != right.resource || !left.offset.parameter.empty() ||
          !right.offset.parameter.empty() || !left.length.parameter.empty() ||
          !right.length.parameter.empty() ||
          (left.offset.literal < right.offset.literal + right.length.literal &&
           right.offset.literal < left.offset.literal + left.length.literal));
}

using pointer_accesses = std::map<clang::ParmVarDecl const *, access *>;

auto referenced_parameter(clang::Expr const &expression)
    -> clang::ParmVarDecl const * {
  auto const *reference =
      llvm::dyn_cast<clang::DeclRefExpr>(expression.IgnoreParenImpCasts());

  return reference ? llvm::dyn_cast<clang::ParmVarDecl>(reference->getDecl())
                   : nullptr;
}

class analyzer {
public:
  explicit analyzer(clang::ASTContext &context)
      : sources_(context.getSourceManager()) {}

  bool error(clang::SourceLocation location, StringRef message) const {
    // The frontend has already ended its diagnostics session for this file.
    auto const position = sources_.getPresumedLoc(location);

    auto &output = llvm::errs();

    if (position.isValid())
      output << position.getFilename() << ':' << position.getLine() << ':'
             << position.getColumn() << ": ";

    output << "sched-flow: error: " << message << '\n';

    return false;
  }

  bool parse(clang::TranslationUnitDecl const &unit,
             llvm::json::Object const &runtime);
  plan result;

private:
  bool parse_task(clang::FunctionDecl const &function,
                  llvm::ArrayRef<StringRef> fields);
  bool parse_kernel(clang::FunctionDecl const &function,
                    llvm::ArrayRef<StringRef> fields,
                    llvm::json::Object const *variants);
  bool check_statement(clang::Stmt const &statement,
                       pointer_accesses const &uses);
  bool check_index(clang::Expr const &expression, bool writes,
                   pointer_accesses const &uses);
  bool diagnose_calls(clang::Stmt const &statement);
  bool diagnose_effect(clang::Stmt const &statement,
                       pointer_accesses const &uses);

  clang::SourceManager const &sources_;
  std::vector<prerequisite> prerequisites_;
};

bool analyzer::diagnose_calls(clang::Stmt const &statement) {
  if (auto const *call = llvm::dyn_cast<clang::CallExpr>(&statement)) {
    if (auto const *callee = call->getDirectCallee()) {
      for (auto const *attr : callee->specific_attrs<clang::AnnotateAttr>()) {
        if (attr->getAnnotation() == "sched-flow:blocking")
          return error(call->getExprLoc(), "blocking call in protected task");
      }
    }

    return error(call->getExprLoc(), "unknown callee in protected task");
  }

  for (auto const *child : statement.children()) {
    if (child && !diagnose_calls(*child))
      return false;
  }

  return true;
}

bool analyzer::diagnose_effect(clang::Stmt const &statement,
                               pointer_accesses const &uses) {
  if (auto const *expr = llvm::dyn_cast<clang::Expr>(&statement)) {
    if (auto const *index = llvm::dyn_cast<clang::ArraySubscriptExpr>(
            expr->IgnoreParenImpCasts())) {
      auto const *parameter = referenced_parameter(*index->getBase());

      return (uses.contains(parameter) ||
              diagnose_effect(*index->getBase(), uses)) &&
             diagnose_effect(*index->getIdx(), uses);
    }
    if (expr->getType()->isPointerType())
      return error(expr->getExprLoc(),
                   "escaping borrow or unsupported pointer use");
  }

  for (auto const *child : statement.children()) {
    if (child && !diagnose_effect(*child, uses))
      return false;
  }

  return true;
}

bool analyzer::check_index(clang::Expr const &expression, bool writes,
                           pointer_accesses const &uses) {
  auto const *expr = expression.IgnoreParenImpCasts();
  if (!writes && llvm::isa<clang::IntegerLiteral>(expr))
    return true;
  if (auto const *index = llvm::dyn_cast<clang::ArraySubscriptExpr>(expr)) {
    auto const *parameter = referenced_parameter(*index->getBase());
    auto const *offset = llvm::dyn_cast<clang::IntegerLiteral>(
        index->getIdx()->IgnoreParenImpCasts());

    auto const found = uses.find(parameter);
    if (offset && found != uses.end() && (!writes || found->second->writes)) {
      auto const element = offset->getValue().getLimitedValue();

      auto &region = *found->second;

      if (element < std::numeric_limits<std::uint32_t>::max() &&
          (!region.length.parameter.empty() ||
           element < region.length.literal)) {
        region.minimum_length = std::max(
            region.minimum_length, static_cast<std::uint32_t>(element + 1));

        return true;
      }
    }
  }

  return error(expression.getExprLoc(),
               "undeclared side effect or out-of-range byte access");
}

bool analyzer::check_statement(clang::Stmt const &statement,
                               pointer_accesses const &uses) {
  if (!diagnose_calls(statement) || !diagnose_effect(statement, uses))
    return false;
  if (auto const *ret = llvm::dyn_cast<clang::ReturnStmt>(&statement))
    return !ret->getRetValue() || check_index(*ret->getRetValue(), false, uses);

  if (auto const *op = llvm::dyn_cast<clang::BinaryOperator>(&statement);
      op && op->getOpcode() == clang::BO_Assign)
    return check_index(*op->getLHS(), true, uses) &&
           check_index(*op->getRHS(), false, uses);

  if (llvm::isa<clang::ForStmt, clang::WhileStmt, clang::DoStmt,
                clang::CXXForRangeStmt>(statement))
    return error(statement.getBeginLoc(),
                 "unbounded expansion: loops are outside the recipe language");

  return error(statement.getBeginLoc(),
               "undeclared side effect or unsupported task statement");
}

bool analyzer::parse_task(clang::FunctionDecl const &function,
                          llvm::ArrayRef<StringRef> fields) {
  task node;

  auto const loc = function.getLocation();
  if (fields.size() != 7 || !valid_name(fields[1]) ||
      (fields[2] != "cpu" && fields[2] != "io" && fields[2] != "control") ||
      !decimal(fields[3], node.class_id) || !decimal(fields[4], node.target) ||
      (fields[5] != "useful" && fields[5] != "cleanup"))
    return error(loc, "invalid task annotation");
  if (fields[6] != "1")
    return error(loc, "unbounded expansion or unsupported bound (expected 1)");

  if (result.tasks.size() == 128)
    return error(loc, "recipe exceeds the 128-node analysis bound");
  if (std::ranges::any_of(result.tasks, [&](task const &other) {
        return other.name == fields[1];
      }))
    return error(loc, "duplicate task name");

  auto const *body = llvm::dyn_cast_or_null<clang::CompoundStmt>(
      function.doesThisDeclarationHaveABody() ? function.getBody() : nullptr);
  auto const *type = function.getType()->getAs<clang::FunctionProtoType>();

  auto const returns = function.getReturnType().getCanonicalType();
  if (returns->isPointerType() || returns->isReferenceType())
    return error(loc, "escaping borrow in task result");

  if (function.isConsteval() || function.isInlined() ||
      !function.isExternallyVisible() ||
      (type && type->getCallConv() != clang::CC_C))
    return error(loc,
                 "expected an ordinary runtime task with external linkage");
  if (!body || !type || !type->isNothrow() || function.isVariadic() ||
      (returns != function.getASTContext().VoidTy &&
       returns != function.getASTContext().UnsignedCharTy))
    return error(
        loc,
        "expected a noexcept leaf definition returning void or unsigned char");

  node.name = fields[1];
  node.domain = fields[2];
  node.kind = fields[5];

  std::map<StringRef, bool> scalar_parameters;

  for (auto const *param : function.parameters()) {
    auto const original = param->getOriginalType().getCanonicalType();
    if (!param->hasAttrs() && !original.hasLocalQualifiers() &&
        original->isSpecificBuiltinType(clang::BuiltinType::UInt) &&
        valid_name(param->getName()))
      scalar_parameters.emplace(param->getName(), false);
  }

  auto resolve = [&](StringRef spelling, range_value &value) {
    if (decimal(spelling, value.literal))
      return true;

    auto const parameter = scalar_parameters.find(spelling);
    if (parameter == scalar_parameters.end())
      return false;

    parameter->second = true;

    value.parameter = spelling;
    if (std::ranges::find(result.range_parameters, spelling) ==
        result.range_parameters.end())
      result.range_parameters.push_back(spelling);

    return true;
  };

  pointer_accesses uses;

  node.accesses.reserve(function.getNumParams());

  for (auto const *param : function.parameters()) {
    if (scalar_parameters.contains(param->getName()))
      continue;

    auto const original = param->getOriginalType().getCanonicalType();

    auto const pointee = original->getPointeeType();
    if (original.hasLocalQualifiers() || !original->isPointerType() ||
        pointee.getLocalUnqualifiedType() !=
            function.getASTContext().UnsignedCharTy)
      return error(param->getLocation(), "expected an ordinary byte pointer");

    auto qualifiers = pointee.getQualifiers();

    qualifiers.removeConst();
    if (!qualifiers.empty())
      return error(param->getLocation(), "expected an ordinary byte pointer");

    auto const *attr = param->getAttr<clang::AnnotateAttr>();

    llvm::SmallVector<StringRef, 5> spec;
    if (attr && param->getAttrs().size() == 1 && attr->args_size() == 0)
      attr->getAnnotation().split(spec, ';');

    access region;

    if (spec.size() != 5 ||
        (spec[0] != "sched-flow:read" && spec[0] != "sched-flow:write") ||
        !decimal(spec[1], region.resource) ||
        !resolve(spec[2], region.offset) || !resolve(spec[3], region.length) ||
        (spec[4] != "borrow" && spec[4] != "transfer"))
      return error(param->getLocation(), "invalid bounded range declaration");

    if (region.length.parameter.empty() &&
        (!region.length.literal ||
         region.length.literal >
             std::numeric_limits<std::uint32_t>::max() - region.offset.literal))
      return error(param->getLocation(), "invalid bounded range extent");

    region.writes = spec[0] == "sched-flow:write";
    region.transfers = spec[4] == "transfer";

    if (pointee.isConstQualified() == region.writes)
      return error(param->getLocation(),
                   "pointer constness disagrees with access mode");

    if (std::ranges::any_of(node.accesses, [&](access other) {
          return ambiguous(region, other);
        }))
      return error(param->getLocation(), "alias ambiguity within task");

    node.accesses.push_back(region);
    uses.emplace(param, &node.accesses.back());
  }

  if (std::ranges::any_of(scalar_parameters,
                          [](auto const &entry) { return !entry.second; })) {
    return error(loc,
                 "unsigned task parameter is unused by range declarations");
  }

  for (auto const *statement : body->body()) {
    if (!check_statement(*statement, uses))
      return false;
  }

  result.tasks.push_back(std::move(node));

  return true;
}

bool analyzer::parse_kernel(clang::FunctionDecl const &function,
                            llvm::ArrayRef<StringRef> fields,
                            llvm::json::Object const *variants) {
  auto const loc = function.getLocation();

  kernel item;

  if (fields.size() != 9 || !valid_name(fields[1]) ||
      !function.getReturnType()->isVoidType() || function.getNumParams() != 0 ||
      function.isVariadic() || function.doesThisDeclarationHaveABody() ||
      !decimal(fields[6], item.hops) || item.hops > 255 ||
      !decimal(fields[7], item.rounds) || item.rounds > 255 ||
      (fields[8] != "true" && fields[8] != "false"))
    return error(loc, "invalid built-in kernel descriptor");
  if (std::ranges::any_of(result.kernels, [&](kernel const &other) {
        return other.name == fields[1];
      }))
    return error(loc, "duplicate kernel name");
  if (!variants ||
      !array_contains(variants->getArray("built_kernels"), fields[2]))
    return error(loc, "kernel is not built into the selected runtime");
  if (!array_contains(variants->getArray("built_variants"), fields[3]) ||
      (fields[3] != "avx2" && fields[3] != "avx2_fma" &&
       fields[3] != "avx512f"))
    return error(loc, "unsupported ISA in the selected runtime");

  using namespace sched_flow::cpu;

  auto const isa = fields[3] == "avx2"       ? vector_isa::avx2
                   : fields[3] == "avx2_fma" ? vector_isa::avx2_fma
                                             : vector_isa::avx512f;
  if ((fields[2] != "affine_f32" && fields[2] != "probe_u32") ||
      (fields[4] != "split" && fields[4] != "fused") ||
      (fields[5] != "temporal" && fields[5] != "streaming"))
    return error(loc, "incompatible numerical policy or kernel settings");

  item.prefetch = fields[8] == "true";

  auto const declaration = kernel_manifest{
      fields[2] == "affine_f32" ? kernel_kind::affine_f32
                                : kernel_kind::probe_u32,
      isa,
      fields[4] == "split" ? numerical_mode::split : numerical_mode::fused,
      fields[5] == "temporal" ? store_mode::temporal : store_mode::streaming,
      static_cast<std::uint8_t>(item.hops),
      static_cast<std::uint8_t>(item.rounds),
      item.prefetch};
  if (!kernels::valid_manifest(declaration))
    return error(loc, "incompatible numerical policy or kernel settings");

  item.name = fields[1];
  item.kind = fields[2];
  item.isa = fields[3];
  item.numerical = fields[4];
  item.stores = fields[5];

  result.kernels.push_back(item);

  return true;
}

bool analyzer::parse(clang::TranslationUnitDecl const &unit,
                     llvm::json::Object const &runtime) {
  auto const *variants = runtime.getObject("partial_modules")->getObject("VEC");

  for (auto const *decl : unit.decls()) {
    if (decl->isImplicit())
      continue;

    auto const *function = llvm::dyn_cast<clang::FunctionDecl>(decl);
    if (!function ||
        (decl->hasAttrs() &&
         !std::ranges::all_of(decl->getAttrs(), [](clang::Attr const *attr) {
           return llvm::isa<clang::AnnotateAttr>(attr);
         })))
      return error(decl->getLocation(),
                   "expected a top-level function with only recipe attributes");

    bool task_seen = false;

    bool requires_task = false;

    bool other_role = false;

    auto const node_id = result.tasks.size();

    for (auto const *attr : decl->specific_attrs<clang::AnnotateAttr>()) {
      auto tag = attr->getAnnotation();
      if (!tag.consume_front(prefix))
        continue;

      llvm::SmallVector<StringRef, 9> fields;
      tag.split(fields, ';');

      auto const loc = attr->getLocation();
      if (attr->isInherited() || attr->args_size() != 0)
        return error(loc, "expected a recipe annotation on a single top-level "
                          "function declaration");

      if (fields[0] == "task" && !task_seen) {
        if (!parse_task(*function, fields))
          return false;

        task_seen = true;
      } else if (fields[0] == "after" && fields.size() == 3 &&
                 (fields[2] == "require_success" ||
                  fields[2] == "after_terminal")) {
        prerequisites_.push_back({node_id, fields[1], fields[2], loc});

        requires_task = true;
      } else if (fields[0] == "kernel" && !other_role) {
        if (!parse_kernel(*function, fields, variants))
          return false;

        other_role = true;
      } else if (fields[0] == "flow" && !other_role && result.name.empty() &&
                 fields.size() == 2 && valid_name(fields[1]) &&
                 function->getReturnType()->isVoidType() &&
                 function->getNumParams() == 0 && !function->isVariadic()) {
        result.name = fields[1];
        other_role = true;
      } else if (fields[0] == "blocking" && fields.size() == 1 && !other_role) {
        other_role = true;
      } else {
        return error(loc, "unknown, invalid or duplicate recipe annotation");
      }
    }
    if ((requires_task && !task_seen) || (task_seen && other_role))
      return error(decl->getLocation(), "incompatible function annotations");
    if (!task_seen && function->doesThisDeclarationHaveABody())
      return error(decl->getLocation(),
                   "unannotated function definition in recipe");
  }

  if (result.name.empty())
    return error({}, "expected exactly one named flow descriptor");

  if (result.tasks.empty())
    return error({}, "no task definitions in the recipe");

  auto const count = result.tasks.size();
  std::vector reachable(count, std::vector<bool>(count));

  for (auto const &require : prerequisites_) {
    auto const it = std::ranges::find(result.tasks, require.name, &task::name);
    if (it == result.tasks.end())
      return error(require.location, "unknown prerequisite task");

    auto const from = static_cast<std::size_t>(it - result.tasks.begin());
    if (reachable[from][require.successor])
      return error(require.location, "duplicate dependency");

    reachable[from][require.successor] = true;
    result.edges.push_back({from, require.successor, require.policy});
  }

  for (std::size_t via = 0; via < count; ++via)
    for (std::size_t from = 0; from < count; ++from)
      for (std::size_t to = 0; to < count; ++to)
        reachable[from][to] =
            reachable[from][to] || (reachable[from][via] && reachable[via][to]);
  for (std::size_t from = 0; from < count; ++from) {
    if (reachable[from][from])
      return error({}, "cyclic dependency");
    for (std::size_t to = from + 1; to < count; ++to) {
      if (reachable[from][to] || reachable[to][from])
        continue;
      for (auto first : result.tasks[from].accesses)
        for (auto second : result.tasks[to].accesses)
          if (ambiguous(first, second))
            return error(
                {}, "alias ambiguity: order the potentially conflicting tasks");
    }
  }

  return true;
}

} // namespace

std::optional<plan> analyze(clang::ASTContext &context,
                            llvm::json::Object const &runtime) {
  analyzer analysis(context);
  if (!analysis.parse(*context.getTranslationUnitDecl(), runtime))
    return std::nullopt;

  return std::move(analysis.result);
}

} // namespace sched_flow::compiler
