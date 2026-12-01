#pragma once

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <vector>

namespace gisk::core {

struct CapabilityEntry {
    std::string id;
    std::string version;
    std::string name;
    std::string description;
    std::string usage_guidance;
    nlohmann::json method_guidance;
    std::string development_status; // e.g. "EXPERIMENTAL", "OPERATIONAL"
    std::string computational_validation;
    std::string scientific_validation;
    nlohmann::json input_schema;
    nlohmann::json output_schema;
    nlohmann::json parameters;
    std::vector<std::string> requirements;
    std::vector<std::string> operational_limits;
    std::vector<std::string> known_limitations;

    [[nodiscard]] nlohmann::json to_json() const;
};

/// Single queryable registry of all GIS-K capabilities (GIS-K-DEV-002 §4).
class CapabilityCatalog {
public:
    [[nodiscard]] static const std::vector<CapabilityEntry>& all();
    [[nodiscard]] static std::optional<CapabilityEntry> find(const std::string& id);
    [[nodiscard]] static nlohmann::json to_json();
};

} // namespace gisk::core
