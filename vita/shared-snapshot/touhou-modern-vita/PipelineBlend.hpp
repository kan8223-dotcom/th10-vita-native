#pragma once
#include <type_traits>
#include <utility>

namespace touhou::sdl {
struct BlendSelection {
    unsigned source, destination, equation;
    unsigned alphaSource, alphaDestination, alphaEquation;
};
namespace detail {
template<class T, class = void> struct HasSeparateAlpha : std::false_type {};
template<class T> struct HasSeparateAlpha<T, std::void_t<
    decltype(std::declval<const T&>().separateAlphaBlend),
    decltype(std::declval<const T&>().sourceAlphaBlend),
    decltype(std::declval<const T&>().destinationAlphaBlend),
    decltype(std::declval<const T&>().alphaBlendEquation)>> : std::true_type {};
}
// Earlier engines expose only the shared RGB/alpha state. TH15 additionally
// uses independent alpha accumulation to build its overlay masks.
template<class Pipeline> constexpr BlendSelection blend_selection(const Pipeline& p) {
    BlendSelection result{unsigned(p.sourceBlend), unsigned(p.destinationBlend),
        unsigned(p.blendEquation), unsigned(p.sourceBlend),
        unsigned(p.destinationBlend), unsigned(p.blendEquation)};
    if constexpr (detail::HasSeparateAlpha<Pipeline>::value) {
        if (p.separateAlphaBlend) {
            result.alphaSource = unsigned(p.sourceAlphaBlend);
            result.alphaDestination = unsigned(p.destinationAlphaBlend);
            result.alphaEquation = unsigned(p.alphaBlendEquation);
        }
    }
    return result;
}
}
