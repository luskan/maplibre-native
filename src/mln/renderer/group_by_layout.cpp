#include <mln/renderer/group_by_layout.hpp>
#include <mln/util/hash.hpp>
#include <mln/util/instrumentation.hpp>
#include <mln/style/filter.hpp>
#include <mln/style/layers/line_layer_impl.hpp>

#include <mln/style/conversion/stringify.hpp>
#include <mln/util/rapidjson.hpp>

#include <rapidjson/writer.h>
#include <rapidjson/stringbuffer.h>

namespace mln {

bool LayoutGroupKey::operator==(const LayoutGroupKey& other) const {
    // Fast path: compare pointers and scalars first
    if (typeInfo != other.typeInfo) return false;
    if (minZoom != other.minZoom) return false;
    if (maxZoom != other.maxZoom) return false;
    if (visibility != other.visibility) return false;

    // Compare source strings
    if (source != other.source) return false;
    if (sourceLayer != other.sourceLayer) return false;

    // Filter comparison - prefer pointer equality
    if (filterExpression != other.filterExpression) {
        if (!filterExpression || !other.filterExpression) return false;
        // Deep comparison if pointers differ
        if (*filterExpression != *other.filterExpression) return false;
    }

    return !impl->hasLayoutDifference(*other.impl);
}

namespace {

LayoutGroupKey createGroupKey(const style::Layer::Impl& impl) {
    LayoutGroupKey key;
    key.typeInfo = impl.getTypeInfo();
    key.source = impl.source;
    key.sourceLayer = impl.sourceLayer;
    key.minZoom = impl.minZoom;
    key.maxZoom = impl.maxZoom;
    key.visibility = impl.visibility;
    key.filterExpression = impl.filter.expression.value_or(nullptr);
    key.impl = &impl;
    return key;
}

} // anonymous namespace

GroupMap groupLayers(const std::vector<Immutable<style::LayerProperties>>& layers) {
    MLN_TRACE_FUNC();

    GroupMap groupMap;
    groupMap.reserve(layers.size());

    for (auto layer : layers) {
        groupMap[createGroupKey(*layer->baseImpl)].push_back(std::move(layer));
    }
    return groupMap;
}

void shareLineGeometry(GroupMap& groups, const std::string& lower, const std::string& upper)
{
  if (lower.empty() || upper.empty() || lower == upper) return;
  auto first = groups.end();
  auto second = groups.end();
  for (auto it = groups.begin(); it != groups.end(); ++it)
  {
    if (it->second.size() != 1 || it->first.typeInfo != style::LineLayer::Impl::staticTypeInfo()) continue;
    const auto& id = it->first.impl->id;
    if (id == lower) first = it;
    if (id == upper) second = it;
  }
  if (first == groups.end() || second == groups.end()) return;

  const auto& a = first->first;
  const auto& b = second->first;
  if (a.source != b.source || a.sourceLayer != b.sourceLayer || a.minZoom != b.minZoom || a.maxZoom != b.maxZoom ||
      a.visibility != b.visibility || !a.filterExpression || !b.filterExpression ||
      a.filterExpression->serialize() != b.filterExpression->serialize())
    return;
  const auto& left = static_cast<const style::LineLayer::Impl&>(*a.impl);
  const auto& right = static_cast<const style::LineLayer::Impl&>(*b.impl);
  const auto simple = [](const style::LineLayer::Impl& line)
  {
    return !line.layout.get<style::LineJoin>().isExpression() &&
           line.layout.get<style::LineTrafficRole>().isUndefined() &&
           line.layout.get<style::LineRoadComposite>().isUndefined() &&
           line.layout.get<style::LineSortKey>().isUndefined() && !line.hasRoadGuard() &&
           line.paint.get<style::LinePattern>().value.isUndefined() &&
           line.paint.get<style::LineDasharray>().value.isUndefined() &&
           line.paint.get<style::LineGradient>().value.isUndefined();
  };
  if (!simple(left) || !simple(right) || left.layout != right.layout) return;

  // Paint changes must still invalidate the original layers. Only this tile's layout shares the tessellation.
  first->second.push_back(second->second.front());
  groups.erase(second);
}

} // namespace mln

// std::hash specialization (outside namespace)
std::size_t std::hash<mln::LayoutGroupKey>::operator()(const mln::LayoutGroupKey& key) const noexcept {
    using mln::util::hash_combine;

    std::size_t seed = 0;

    // Hash stable pointers and scalars only (NOT layout)
    hash_combine(seed, reinterpret_cast<std::size_t>(key.typeInfo));
    hash_combine(seed, std::hash<std::string>{}(key.source));
    hash_combine(seed, std::hash<std::string>{}(key.sourceLayer));
    hash_combine(seed, std::hash<float>{}(key.minZoom));
    hash_combine(seed, std::hash<float>{}(key.maxZoom));
    hash_combine(seed, static_cast<bool>(key.visibility));
    hash_combine(seed, reinterpret_cast<std::size_t>(key.filterExpression.get()));

    // Note: We intentionally DON'T hash the layout here
    // This means keys with same source/zoom/type/filter but different layouts
    // will hash to the same bucket, then operator== distinguishes them

    return seed;
}
