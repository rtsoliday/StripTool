#include "core/model.h"

#include <algorithm>

namespace striptool {

bool Rgba16::operator==(const Rgba16& other) const {
  return red == other.red && green == other.green && blue == other.blue &&
         alpha == other.alpha;
}

bool CurveConfiguration::applyMetadata(const ChannelMetadata& metadata) {
  if (metadata.connection != ConnectionState::Connected &&
      metadata.connection != ConnectionState::Stale) return false;
  bool changed = false;
  const auto discover = [&changed](auto& field, bool configured, bool& discovered,
                                   const auto& value) {
    if (!discovered) changed = true;
    discovered = true;
    if (!configured && field != value) {
      field = value;
      changed = true;
    }
  };
  if (!metadata.description.empty())
    discover(comment, commentSet, commentDiscovered, metadata.description);
  if (!metadata.units.empty())
    discover(units, unitsSet, unitsDiscovered, metadata.units);
  if (!metadata.units.empty() || metadata.displayMinimum || metadata.displayMaximum)
    discover(precision, precisionSet, precisionDiscovered, std::clamp(metadata.precision, 0, 20));
  if (metadata.displayMinimum)
    discover(minimum, minimumSet, minimumDiscovered, *metadata.displayMinimum);
  if (metadata.displayMaximum)
    discover(maximum, maximumSet, maximumDiscovered, *metadata.displayMaximum);
  return changed;
}

void CurveConfiguration::clearDiscoveredMetadata() {
  const CurveConfiguration defaults;
  if (commentDiscovered && !commentSet) comment = defaults.comment;
  if (unitsDiscovered && !unitsSet) units = defaults.units;
  if (precisionDiscovered && !precisionSet) precision = defaults.precision;
  if (minimumDiscovered && !minimumSet) minimum = defaults.minimum;
  if (maximumDiscovered && !maximumSet) maximum = defaults.maximum;
  commentDiscovered = unitsDiscovered = precisionDiscovered = false;
  minimumDiscovered = maximumDiscovered = false;
}

StripToolModel makeDefaultModel() {
  StripToolModel model;
  model.colors.curves = {{{0, 0, 65535, 65535},
                          {32896, 32896, 0, 65535},
                          {42405, 10794, 10794, 65535},
                          {24415, 40606, 41120, 65535},
                          {65535, 42405, 0, 65535},
                          {41120, 8224, 41120, 65535},
                          {65535, 0, 0, 65535},
                          {65535, 55255, 0, 65535},
                          {48316, 36751, 36751, 65535},
                          {39578, 52685, 12850, 65535}}};
  for (std::size_t i = 0; i < model.curves.size(); ++i) {
    model.curves[i].name = "Curve" + std::to_string(i);
  }
  return model;
}

}  // namespace striptool
