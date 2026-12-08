#include <cstddef>

#undef HWY_TARGET_INCLUDE
#define HWY_TARGET_INCLUDE "highway_affine.cpp"
#include <hwy/foreach_target.h>
#include <hwy/highway.h>

HWY_BEFORE_NAMESPACE();
namespace affine_reference {
namespace HWY_NAMESPACE {
std::size_t apply(const float *input, float *output, std::size_t size,
                  float scale, float bias) {
  namespace hn = hwy::HWY_NAMESPACE;
  const hn::ScalableTag<float> tag;
  const auto lanes = hn::Lanes(tag);
  const auto factor = hn::Set(tag, scale);
  const auto offset = hn::Set(tag, bias);
  std::size_t index = 0;
  for (; index + lanes <= size; index += lanes) {
    auto values = hn::LoadU(tag, input + index);
    hn::StoreU(hn::Add(hn::Mul(values, factor), offset), tag, output + index);
  }
  for (; index < size; ++index)
    output[index] = input[index] * scale + bias;
  return lanes;
}
} // namespace HWY_NAMESPACE
} // namespace affine_reference
HWY_AFTER_NAMESPACE();

#if HWY_ONCE
namespace affine_reference {
HWY_EXPORT(apply);
std::size_t highway_affine(const float *input, float *output, std::size_t size,
                           float scale, float bias) {
  return HWY_DYNAMIC_DISPATCH(apply)(input, output, size, scale, bias);
}
} // namespace affine_reference
#endif
