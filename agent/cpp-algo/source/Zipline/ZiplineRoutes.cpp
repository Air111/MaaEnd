#include "ZiplineRoutes.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

#include <meojson/json.hpp>

#include <MaaUtils/Logger.h>

#include "../Common/paths.h"

namespace zipline
{

namespace
{

constexpr const char* kRoutesFileName = "ZiplineRoutes.json";

// 送货点坐标由生成器给出, 手工改过一两位小数时仍应命中同一条
constexpr double kGoalMatchWu = 1.0;
// 两层可走面可能共用同一平面坐标, 高度只用来消歧, 缺省时不参与匹配
constexpr double kGoalDeckMatchWu = 1.0;
// 1.7.2 把 map02 底图原点从 x=1536 改到 1632; version 1 的 goal 存的是旧底图像素,
// 读入时平移一次, 否则和新 pipeline 的终点永远差 96 px, 所有保存路径都会失配.
constexpr int kRoutesVersion = 2;
constexpr double kLegacyMap02GoalShiftX = 96.0;

std::optional<double> number_at(const json::object& obj, const char* key)
{
    if (!obj.contains(key) || !obj.at(key).is_number()) {
        return std::nullopt;
    }
    const double value = obj.at(key).as_double();
    if (!std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

bool parse_goal(const json::object& obj, double& x, double& y)
{
    if (!obj.contains("goal") || !obj.at("goal").is_array()) {
        return false;
    }
    const auto& goal = obj.at("goal").as_array();
    if (goal.size() != 2 || !goal[0].is_number() || !goal[1].is_number()) {
        return false;
    }
    x = goal[0].as_double();
    y = goal[1].as_double();
    return std::isfinite(x) && std::isfinite(y);
}

bool parse_towers(const json::object& obj, std::vector<ZiplineMark>& towers)
{
    if (!obj.contains("towers") || !obj.at("towers").is_array()) {
        return false;
    }
    for (const auto& value : obj.at("towers").as_array()) {
        if (!value.is_object()) {
            continue;
        }
        const auto& mark_obj = value.as_object();
        const std::optional<double> x = number_at(mark_obj, "x");
        const std::optional<double> y = number_at(mark_obj, "y");
        const std::optional<double> z = number_at(mark_obj, "z");
        if (!x || !y || !z) {
            continue;
        }
        ZiplineMark mark;
        mark.template_id = mark_obj.get("template_id", std::string {});
        mark.level_id = mark_obj.get("level_id", std::string {});
        mark.x = *x;
        mark.y = *y;
        mark.z = *z;
        towers.push_back(std::move(mark));
    }
    // 一根架子连不成链, 规划时也没法跳
    return towers.size() >= 2;
}

// 旧文件没有 e_hops, 一律按不按 E 处理; 长度对不上时截断或补 false
void parse_e_hops(const json::object& obj, size_t hop_count, std::vector<bool>& e_hops)
{
    e_hops.assign(hop_count, false);
    if (!obj.contains("e_hops") || !obj.at("e_hops").is_array()) {
        return;
    }
    const auto& values = obj.at("e_hops").as_array();
    const size_t count = std::min(hop_count, values.size());
    for (size_t i = 0; i < count; ++i) {
        e_hops[i] = values[i].is_boolean() && values[i].as_boolean();
    }
}

} // namespace

std::filesystem::path ZiplineRoutes::DefaultPath()
{
    return common::UserDataPath("debug/record") / kRoutesFileName;
}

bool ZiplineRoutes::load(const std::filesystem::path& path)
{
    routes_.clear();

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        LogInfo << "ZiplineRoutes: no edited route yet" << VAR(path);
        return true;
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        LogError << "ZiplineRoutes: open failed" << VAR(path);
        return false;
    }

    const std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (raw.empty()) {
        LogInfo << "ZiplineRoutes: empty record" << VAR(path);
        return true;
    }

    const auto parsed = json::parse(raw);
    if (!parsed || !parsed->is_object()) {
        LogError << "ZiplineRoutes: record is not a json object" << VAR(path);
        return false;
    }

    const auto& root = parsed->as_object();
    if (!root.contains("routes") || !root.at("routes").is_array()) {
        LogWarn << "ZiplineRoutes: record has no routes array, treated as empty" << VAR(path);
        return true;
    }

    int version = 1;
    if (root.contains("version") && root.at("version").is_number()) {
        version = static_cast<int>(root.at("version").as_double());
    }

    size_t dropped = 0;
    size_t migrated = 0;
    for (const auto& entry : root.at("routes").as_array()) {
        if (!entry.is_object()) {
            ++dropped;
            continue;
        }
        const auto& obj = entry.as_object();

        ZiplineSavedRoute route;
        route.account_id = obj.get("account_id", std::string {});
        route.zone_name = obj.get("zone_name", std::string {});
        route.label = obj.get("label", std::string {});
        route.goal_deck_y = number_at(obj, "goal_deck_y");
        if (route.zone_name.empty() || !parse_goal(obj, route.goal_x, route.goal_y) || !parse_towers(obj, route.towers)) {
            ++dropped;
            continue;
        }
        if (version < kRoutesVersion && route.zone_name == "map02base") {
            route.goal_x += kLegacyMap02GoalShiftX;
            ++migrated;
        }
        parse_e_hops(obj, route.towers.size() - 1, route.e_hops);

        routes_.push_back(std::move(route));
    }

    if (migrated != 0) {
        LogInfo << "ZiplineRoutes: shifted legacy map02 goals to the 1.7.2 base origin" << VAR(migrated) << VAR(version);
    }
    if (dropped != 0) {
        LogWarn << "ZiplineRoutes: dropped malformed entries" << VAR(dropped) << VAR(path);
    }
    LogInfo << "ZiplineRoutes: loaded" << VAR(path) << VAR(routes_.size());
    return true;
}

const ZiplineSavedRoute* ZiplineRoutes::find(
    const std::string& account_id,
    const std::string& zone_name,
    double goal_x,
    double goal_y,
    std::optional<double> goal_deck_y) const
{
    const ZiplineSavedRoute* best = nullptr;
    double best_distance = kGoalMatchWu;
    for (const ZiplineSavedRoute& route : routes_) {
        if (!route.account_id.empty() && route.account_id != account_id) {
            continue;
        }
        if (route.zone_name != zone_name) {
            continue;
        }
        if (goal_deck_y && route.goal_deck_y && std::abs(*goal_deck_y - *route.goal_deck_y) > kGoalDeckMatchWu) {
            continue;
        }
        const double distance = std::hypot(route.goal_x - goal_x, route.goal_y - goal_y);
        if (distance <= best_distance) {
            best = &route;
            best_distance = distance;
        }
    }
    return best;
}

} // namespace zipline
