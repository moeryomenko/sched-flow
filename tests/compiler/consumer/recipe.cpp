[[clang::annotate("sched-flow:flow;example")]] void example_descriptor();

[[clang::annotate("sched-flow:blocking")]] void wait_for_io() noexcept;
[[clang::annotate("sched-flow:blocking")]]
unsigned char const *blocking_buffer() noexcept;
unsigned char const *unknown_buffer() noexcept;
void unknown() noexcept;

[[clang::annotate("sched-flow:task;produce;cpu;1;1;useful;1")]]
void produce([[clang::annotate(
    "sched-flow:write;0;0;8;borrow")]] unsigned char *data) noexcept {
  data[0] = 37;
}

[[clang::annotate("sched-flow:task;consume;cpu;1;1;useful;1")]]
[[clang::annotate("sched-flow:after;produce;require_success")]]
unsigned char consume([[clang::annotate(
    "sched-flow:read;0;0;8;borrow")]] unsigned char const *data) noexcept {
  return data[0];
}

[[clang::annotate(
    "sched-flow:kernel;affine;affine_f32;avx2;split;temporal;0;0;false")]]
void affine_descriptor();
