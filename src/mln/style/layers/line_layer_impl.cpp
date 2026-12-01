#include <mln/style/layers/line_layer_impl.hpp>

namespace mln {
namespace style {

bool LineLayer::Impl::hasLayoutDifference(const Layer::Impl& other) const {
    assert(other.getTypeInfo() == getTypeInfo());
    const auto& impl = static_cast<const style::LineLayer::Impl&>(other);
    // A road composite with a guard drops its bucket when the tile has no guard table, so a change needs a new layout.
    return filter != impl.filter || visibility != impl.visibility || layout != impl.layout ||
           paint.hasDataDrivenPropertyDifference(impl.paint) || hasRoadGuard() != impl.hasRoadGuard();
}

bool LineLayer::Impl::hasRoadGuard() const {
    const auto& width = paint.get<LineRoadGuardWidth>().value;
    return !width.isUndefined() && !(width.isConstant() && width.asConstant() == 0.0f);
}

} // namespace style
} // namespace mln
