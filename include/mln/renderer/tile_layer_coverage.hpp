#pragma once

#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace mln
{

// An ordered custom draw can replace later translucent tile layers for this pass only.
class TileLayerCoverage
{
public:
  using Layers = std::unordered_set<std::string>;
  using Selection = std::shared_ptr<const Layers>;

  void include(Selection layers)
  {
    if(layers && !layers->empty())
      groups.push_back(std::move(layers));
  }

  bool contains(const std::string& id) const
  {
    for(const auto& group : groups)
      if(group->contains(id))
        return true;
    return false;
  }

  void clear() { groups.clear(); }

private:
  std::vector<Selection> groups;
};

} // namespace mln
