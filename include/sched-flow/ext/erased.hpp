#pragma once

#include <sched-flow/execution.hpp>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

namespace sched_flow::ext {

namespace erased_detail {

template <class... Ts>
concept distinct =
    std::same_as<execution::detail::type_list<Ts...>,
                 typename execution::detail::unique_types<
                     execution::detail::type_list<>, Ts...>::type>;

template <class Query, class Result>
inline constexpr bool valid_query_result = std::destructible<Result>;

template <class Result>
inline constexpr bool valid_query_result<get_allocator_t, Result> =
    sched_flow::detail::simple_allocator<Result>;

template <class Result>
inline constexpr bool valid_query_result<get_stop_token_t, Result> =
    stoppable_token<Result>;

template <class Result>
inline constexpr bool valid_query_result<execution::get_scheduler_t, Result> =
    execution::scheduler<Result>;

template <class Result>
inline constexpr bool
    valid_query_result<execution::get_delegation_scheduler_t, Result> =
        execution::scheduler<Result>;

template <class Tag, class Result>
inline constexpr bool
    valid_query_result<execution::get_completion_scheduler_t<Tag>, Result> =
        execution::scheduler<Result>;

template <class> struct query_entry;

template <class Result, class Query>
  requires std::is_class_v<Query> &&
           std::same_as<Query, std::remove_cv_t<Query>> &&
           valid_query_result<Query, Result>
struct query_entry<Result(Query)> {
  using key = Query;
  const void *target;
  Result (*invoke)(const void *, const Query &) noexcept;

  template <class R>
  static constexpr bool supported =
      (!std::is_reference_v<Result> ||
       std::is_lvalue_reference_v<execution::env_of_t<R>>) &&
      requires(const std::remove_reference_t<execution::env_of_t<R>> &env,
               const Query &key) {
        { env.query(key) } noexcept -> std::same_as<Result>;
      };

  template <class R>
  explicit query_entry(R &receiver) noexcept
      : target(std::addressof(receiver)),
        invoke([](const void *object, const Query &key) noexcept -> Result {
          const auto &env = execution::get_env(*static_cast<const R *>(object));
          return env.query(key);
        }) {}

  Result query(const Query &key) const noexcept { return invoke(target, key); }
};

} // namespace erased_detail

template <class... Entries>
  requires(requires { typename erased_detail::query_entry<Entries>::key; } &&
           ...) &&
          erased_detail::distinct<
              typename erased_detail::query_entry<Entries>::key...>
struct erased_queries {};

namespace erased_detail {

template <class Contract> struct environment;

template <class... Entries>
struct environment<erased_queries<Entries...>>
    : private query_entry<Entries>... {
  using query_entry<Entries>::query...;

  template <class Query>
    requires(!(std::same_as<Query, typename query_entry<Entries>::key> || ...))
  void query(const Query &) const = delete;

  template <class R>
  static constexpr bool supported =
      (query_entry<Entries>::template supported<R> && ...);

  template <class R>
  explicit environment(R &receiver) noexcept
      : query_entry<Entries>(receiver)... {}
};

template <class> struct completion_entry;

template <class Tag, class... Args> struct completion_entry<Tag(Args...)> {
  using dispatch_signature = Tag(Args &&...);
  void (*invoke)(void *, Args &&...) noexcept;

  template <class R>
  explicit completion_entry(std::in_place_type_t<R>) noexcept
      : invoke([](void *object, Args &&...args) noexcept {
          Tag{}(std::move(*static_cast<R *>(object)),
                std::forward<Args>(args)...);
        }) {}
};

template <class Signature, class... Sigs>
inline constexpr bool declares_dispatch =
    (std::same_as<Signature,
                  typename completion_entry<Sigs>::dispatch_signature> ||
     ...);

} // namespace erased_detail

template <class Signatures, class EnvContract = erased_queries<>>
class any_receiver;

template <class... Sigs, class... Queries>
  requires erased_detail::distinct<
      typename erased_detail::completion_entry<Sigs>::dispatch_signature...>
class any_receiver<execution::completion_signatures<Sigs...>,
                   erased_queries<Queries...>> {
  using environment = erased_detail::environment<erased_queries<Queries...>>;

public:
  using receiver_concept = execution::receiver_t;

  template <class R>
    requires(!std::same_as<R, any_receiver>) &&
                std::same_as<R, std::remove_cv_t<R>> &&
                execution::receiver_of<
                    R, execution::completion_signatures<Sigs...>> &&
                environment::template
  supported<R> explicit any_receiver(R &receiver) noexcept
      : target_(std::addressof(receiver)), env_(receiver),
        completions_(erased_detail::completion_entry<
                     typename erased_detail::completion_entry<
                         Sigs>::dispatch_signature>(std::in_place_type<R>)...) {
  }

  [[nodiscard]] environment get_env() const noexcept { return env_; }

  template <class... Args>
    requires erased_detail::declares_dispatch<
        execution::set_value_t(Args &&...), Sigs...>
  void set_value(Args &&...args) && noexcept {
    std::get<
        erased_detail::completion_entry<execution::set_value_t(Args && ...)>>(
        completions_)
        .invoke(target_, std::forward<Args>(args)...);
  }

  template <class Error>
    requires erased_detail::declares_dispatch<execution::set_error_t(Error &&),
                                              Sigs...>
  void set_error(Error &&error) && noexcept {
    std::get<erased_detail::completion_entry<execution::set_error_t(Error &&)>>(
        completions_)
        .invoke(target_, std::forward<Error>(error));
  }

  void set_stopped() && noexcept
    requires erased_detail::declares_dispatch<execution::set_stopped_t(),
                                              Sigs...>
  {
    std::get<erased_detail::completion_entry<execution::set_stopped_t()>>(
        completions_)
        .invoke(target_);
  }

private:
  void *target_;
  [[no_unique_address]] environment env_;
  [[no_unique_address]] std::tuple<erased_detail::completion_entry<
      typename erased_detail::completion_entry<Sigs>::dispatch_signature>...>
      completions_;
};

enum class erased_storage_error : std::uint8_t {
  empty_sender,
  size_overflow,
  short_backing,
  misaligned_backing
};

struct erased_storage_requirements {
  std::size_t bytes;
  std::size_t alignment;
};

template <class Signatures, class EnvContract = erased_queries<>>
class any_sender;

class erased_operation {
public:
  using operation_state_concept = execution::operation_state_t;

  erased_operation(const erased_operation &) = delete;
  erased_operation &operator=(const erased_operation &) = delete;
  erased_operation &operator=(erased_operation &&) = delete;

  erased_operation(erased_operation &&other) noexcept
      : receiver_(std::exchange(other.receiver_, nullptr)),
        state_(other.state_), destroy_receiver_(other.destroy_receiver_),
        actions_(other.actions_), heap_alignment_(other.heap_alignment_) {}

  ~erased_operation() {
    if (!receiver_)
      return;

    actions_->destroy(state_);
    destroy_receiver_(receiver_);
    if (heap_alignment_ > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
      ::operator delete(receiver_, std::align_val_t(heap_alignment_));
    else if (heap_alignment_ != 0)
      ::operator delete(receiver_);
  }

  void start() noexcept { actions_->start(state_); }

private:
  template <class, class> friend class any_sender;

  struct state_actions {
    void (*start)(void *) noexcept;
    void (*destroy)(void *) noexcept;
  };

  template <class R>
  erased_operation(R *receiver, void *state, const state_actions &actions,
                   std::size_t heap_alignment) noexcept
      : receiver_(receiver), state_(state),
        destroy_receiver_([](void *object) noexcept {
          std::destroy_at(static_cast<R *>(object));
        }),
        actions_(&actions), heap_alignment_(heap_alignment) {}

  void *receiver_;
  void *state_;
  void (*destroy_receiver_)(void *) noexcept;
  const state_actions *actions_;
  std::size_t heap_alignment_;
};

namespace erased_detail {

template <class, class> inline constexpr bool signature_subset = false;

template <class Source, class... Target>
inline constexpr bool contains_signature =
    (std::same_as<Source, Target> || ...);

template <class... Source, class... Target>
inline constexpr bool
    signature_subset<execution::completion_signatures<Source...>,
                     execution::completion_signatures<Target...>> =
        (contains_signature<Source, Target...> && ...);

struct layout {
  erased_storage_requirements requirements;
  std::size_t state_offset;
};

struct connection_sizes {
  erased_storage_requirements receiver;
  erased_storage_requirements state;
};

constexpr std::expected<layout, erased_storage_error>
layout_for(connection_sizes sizes) noexcept {
  constexpr auto limit = std::numeric_limits<std::size_t>::max();

  const auto [receiver_bytes, receiver_alignment] = sizes.receiver;
  const auto [state_bytes, state_alignment] = sizes.state;
  const auto remainder = receiver_bytes % state_alignment;

  const auto padding = remainder == 0 ? 0 : state_alignment - remainder;
  if (padding > limit - receiver_bytes ||
      state_bytes > limit - receiver_bytes - padding)
    return std::unexpected(erased_storage_error::size_overflow);

  const auto offset = receiver_bytes + padding;

  return layout{
      {offset + state_bytes, std::max(receiver_alignment, state_alignment)},
      offset};
}

} // namespace erased_detail

template <class Signatures, class EnvContract> class any_sender {
  using receiver_view = any_receiver<Signatures, EnvContract>;

  template <class R>
  static constexpr bool compatible_receiver =
      std::is_nothrow_constructible_v<std::decay_t<R>, R> &&
      std::is_constructible_v<receiver_view, std::decay_t<R> &>;

public:
  using sender_concept = execution::sender_t;
  using completion_signatures = Signatures;
  static constexpr std::size_t inline_capacity = 128;
  static constexpr std::size_t inline_alignment = alignof(std::max_align_t);

  template <class S, class Model = std::decay_t<S>>
    requires(!std::same_as<Model, any_sender>) &&
            (sizeof(Model) <= inline_capacity) &&
            (alignof(Model) <= inline_alignment) &&
            std::is_nothrow_constructible_v<Model, S> &&
            std::is_nothrow_move_constructible_v<Model> &&
            execution::sender_to<Model, receiver_view> &&
            erased_detail::signature_subset<
                execution::completion_signatures_of_t<
                    Model, execution::env_of_t<receiver_view>>,
                Signatures> &&
            requires(Model &&source, receiver_view &&receiver) {
              {
                execution::connect(std::move(source), std::move(receiver))
              } noexcept -> std::destructible;
            }
  explicit any_sender(S &&source) noexcept : model_(&model_for<Model>) {
    std::construct_at(reinterpret_cast<Model *>(storage_),
                      std::forward<S>(source));
  }

  any_sender(const any_sender &) = delete;
  any_sender &operator=(const any_sender &) = delete;
  any_sender &operator=(any_sender &&) = delete;

  any_sender(any_sender &&other) noexcept
      : model_(std::exchange(other.model_, nullptr)) {
    if (model_)
      model_->move(*this, other.storage_);
  }

  ~any_sender() {
    if (model_)
      model_->destroy(storage_);
  }

  template <class R>
    requires compatible_receiver<R>
  [[nodiscard]] std::expected<erased_storage_requirements, erased_storage_error>
  requirements() const noexcept {
    const auto layout = storage_for<std::decay_t<R>>();
    if (!layout)
      return std::unexpected(layout.error());

    return layout->requirements;
  }

  template <class R>
    requires compatible_receiver<R>
  [[nodiscard]] std::expected<erased_operation, erased_storage_error>
  connect_checked(std::span<std::byte> backing, R &&receiver) & noexcept {
    const auto layout = storage_for<std::decay_t<R>>();
    if (!layout)
      return std::unexpected(layout.error());

    const auto [bytes, alignment] = layout->requirements;
    if (backing.size() < bytes)
      return std::unexpected(erased_storage_error::short_backing);

    const auto address = reinterpret_cast<std::uintptr_t>(backing.data());
    if (bytes > std::numeric_limits<std::uintptr_t>::max() - address)
      return std::unexpected(erased_storage_error::size_overflow);
    if (address % alignment != 0)
      return std::unexpected(erased_storage_error::misaligned_backing);

    return bind(backing.data(), *layout, std::forward<R>(receiver), 0);
  }

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
  template <class R>
    requires compatible_receiver<R>
  erased_operation connect(R &&receiver) && {
    const auto layout = storage_for<std::decay_t<R>>();
    if (!layout)
      throw std::bad_alloc{};

    const auto [bytes, alignment] = layout->requirements;
    void *backing = alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__
                        ? ::operator new(bytes, std::align_val_t(alignment))
                        : ::operator new(bytes);
    return bind(static_cast<std::byte *>(backing), *layout,
                std::forward<R>(receiver), alignment);
  }
#endif

private:
  struct model {
    void (*move)(any_sender &, std::byte *) noexcept;
    void (*destroy)(void *) noexcept;
    void (*connect)(any_sender &, void *, receiver_view) noexcept;
    erased_storage_requirements state;
    erased_operation::state_actions actions;
  };

  alignas(inline_alignment) std::byte storage_[inline_capacity];
  const model *model_;

  template <class S>
  using state_of = execution::connect_result_t<S, receiver_view>;

  template <class S>
  static constexpr model model_for{
      [](any_sender &destination, std::byte *source) noexcept {
        auto *object = std::launder(reinterpret_cast<S *>(source));
        std::construct_at(reinterpret_cast<S *>(destination.storage_),
                          std::move(*object));
        std::destroy_at(object);
      },
      [](void *source) noexcept {
        std::destroy_at(std::launder(static_cast<S *>(source)));
      },
      [](any_sender &source, void *state, receiver_view receiver) noexcept {
        auto &object = *std::launder(reinterpret_cast<S *>(source.storage_));
        ::new (state) state_of<S>(
            execution::connect(std::move(object), std::move(receiver)));
      },
      {sizeof(state_of<S>), alignof(state_of<S>)},
      {[](void *state) noexcept {
         execution::start(*static_cast<state_of<S> *>(state));
       },
       [](void *state) noexcept {
         std::destroy_at(static_cast<state_of<S> *>(state));
       }}};

  template <class R>
  [[nodiscard]] std::expected<erased_detail::layout, erased_storage_error>
  storage_for() const noexcept {
    if (!model_)
      return std::unexpected(erased_storage_error::empty_sender);

    return erased_detail::layout_for({{sizeof(R), alignof(R)}, model_->state});
  }

  template <class R>
  erased_operation bind(std::byte *backing, erased_detail::layout layout,
                        R &&receiver, std::size_t heap_alignment) noexcept {
    auto *target =
        std::construct_at(reinterpret_cast<std::decay_t<R> *>(backing),
                          std::forward<R>(receiver));
    auto *state = backing + layout.state_offset;
    const auto &type = *std::exchange(model_, nullptr);
    type.connect(*this, state, receiver_view{*target});
    type.destroy(storage_);

    return erased_operation{target, state, type.actions, heap_alignment};
  }
};

template <class Signatures =
              execution::completion_signatures<execution::set_value_t()>,
          class EnvContract = erased_queries<>>
class any_scheduler {
  using sender_type = any_sender<Signatures, EnvContract>;
  class scheduled_sender;

public:
  using scheduler_concept = execution::scheduler_t;

  template <class Sch, class Model = std::remove_cv_t<Sch>>
    requires(!std::same_as<Model, any_scheduler>) &&
                (!std::is_volatile_v<Sch>) &&
                execution::scheduler<const Model &> &&
                requires(const Model &scheduler) {
                  { sender_type{execution::schedule(scheduler)} } noexcept;
                  { static_cast<bool>(scheduler == scheduler) } noexcept;
                } &&
                (!sched_flow::detail::has_query<
                     execution::get_forward_progress_guarantee_t, Model> ||
                 requires(const Model &scheduler) {
                   {
                     scheduler.query(execution::get_forward_progress_guarantee)
                   } noexcept
                       -> std::same_as<execution::forward_progress_guarantee>;
                 })
  explicit any_scheduler(Sch &scheduler) noexcept
      : target_(std::addressof(scheduler)), model_(&model_for<Model>) {}

  [[nodiscard]] scheduled_sender schedule() const noexcept;

  [[nodiscard]] execution::forward_progress_guarantee
  query(execution::get_forward_progress_guarantee_t) const noexcept {
    return model_->progress(target_);
  }

  [[nodiscard]] bool operator==(const any_scheduler &other) const noexcept {
    return model_ == other.model_ && model_->equal(*this, other.target_);
  }

private:
  struct model {
    sender_type (*schedule)(const void *) noexcept;
    execution::forward_progress_guarantee (*progress)(const void *) noexcept;
    bool (*equal)(const any_scheduler &, const void *) noexcept;
  };

  const void *target_;
  const model *model_;

  template <class Sch>
  static constexpr model model_for{
      [](const void *object) noexcept {
        return sender_type{
            execution::schedule(*static_cast<const Sch *>(object))};
      },
      [](const void *object) noexcept {
        return execution::get_forward_progress_guarantee(
            *static_cast<const Sch *>(object));
      },
      [](const any_scheduler &left, const void *right) noexcept {
        return static_cast<bool>(*static_cast<const Sch *>(left.target_) ==
                                 *static_cast<const Sch *>(right));
      }};
};

template <class Signatures, class EnvContract>
class any_scheduler<Signatures, EnvContract>::scheduled_sender {
  friend class any_scheduler;

  struct attributes {
    any_scheduler scheduler;
    [[nodiscard]] any_scheduler
    query(execution::get_completion_scheduler_t<execution::set_value_t>)
        const noexcept {
      return scheduler;
    }
  };

  scheduled_sender(any_scheduler scheduler, sender_type source) noexcept
      : scheduler_(scheduler), source_(std::move(source)) {}

public:
  using sender_concept = execution::sender_t;
  using completion_signatures = Signatures;

  [[nodiscard]] attributes get_env() const noexcept { return {scheduler_}; }

  template <class R>
    requires requires(const sender_type &source) {
      source.template requirements<R>();
    }
  [[nodiscard]] auto requirements() const noexcept {
    return source_.template requirements<R>();
  }

  template <class R>
    requires requires(sender_type &source, std::span<std::byte> bytes, R &&r) {
      source.connect_checked(bytes, std::forward<R>(r));
    }
  [[nodiscard]] auto connect_checked(std::span<std::byte> bytes,
                                     R &&receiver) & noexcept {
    return source_.connect_checked(bytes, std::forward<R>(receiver));
  }

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
  template <class R>
    requires requires(sender_type &&source, R &&r) {
      std::move(source).connect(std::forward<R>(r));
    }
  erased_operation connect(R &&receiver) && {
    return std::move(source_).connect(std::forward<R>(receiver));
  }
#endif

private:
  any_scheduler scheduler_;
  sender_type source_;
};

template <class Signatures, class EnvContract>
auto any_scheduler<Signatures, EnvContract>::schedule() const noexcept
    -> scheduled_sender {
  return scheduled_sender{*this, model_->schedule(target_)};
}

} // namespace sched_flow::ext
