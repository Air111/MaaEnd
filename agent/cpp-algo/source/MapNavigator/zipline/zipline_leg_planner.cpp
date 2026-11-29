#include "zipline_leg_planner.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <MaaFramework/MaaAPI.h>
#include <MaaUtils/Logger.h>

#include "../../Zipline/ZiplineRoutes.h"
#include "../../Zipline/ZiplineStore.h"
#include "../navi_log.h"
#include "../navi_param.h"
#include "../planning/navmesh_path_expander.h"
#include "../planning/navmesh_queries.h"

namespace mapnavigator
{

namespace
{

// 逐条腿累加, 不能覆盖
thread_local ZiplineOutcome g_outcome;

constexpr size_t kMaxExtraPlans = 12;

// 森空岛 saveMarks 的 pos 从角格改为结构中心, 此前导入的坐标按中心算会偏 1~2 格
constexpr const char* kCenterPosSince = "2026-11-26T14:14:51Z";

// 供电结构离架子比这近才会抢走交互面板
constexpr double kMountPoleClearPx = 5.0;
// 让开量加上判定圈仍要够得着架子, 所以只让开判定圈的零头
constexpr double kMountStandOffsetPx = 0.75;
constexpr double kMountStandSnapRadiusPx = 2.0;
constexpr double kMountStandSnapTolPx = 1.0;

struct ZiplineData
{
    zipline::ZiplineFrames frames;
    zipline::ZiplineStore store;
    zipline::ZiplineRoutes routes;
    bool ok = false;
};

std::filesystem::file_time_type file_stamp(const std::filesystem::path& path)
{
    std::error_code ec;
    const auto stamp = std::filesystem::last_write_time(path, ec);
    return ec ? std::filesystem::file_time_type {} : stamp;
}

// 导入会在运行中改写文件, 所以按 mtime 重读; 交出的是快照, 重载只换指针
std::shared_ptr<const ZiplineData> shared_data()
{
    static std::mutex mutex;
    static std::shared_ptr<const ZiplineData> cached;
    static std::filesystem::file_time_type frames_stamp {};
    static std::filesystem::file_time_type store_stamp {};
    static std::filesystem::file_time_type routes_stamp {};

    const std::filesystem::path frames_path = zipline::ZiplineFrames::DefaultPath();
    const std::filesystem::path store_path = zipline::ZiplineStore::DefaultPath();
    const std::filesystem::path routes_path = zipline::ZiplineRoutes::DefaultPath();
    const auto frames_now = file_stamp(frames_path);
    const auto store_now = file_stamp(store_path);
    const auto routes_now = file_stamp(routes_path);

    std::lock_guard<std::mutex> lock(mutex);
    if (cached && frames_now == frames_stamp && store_now == store_stamp && routes_now == routes_stamp) {
        return cached;
    }

    auto reloaded = std::make_shared<ZiplineData>();
    const bool frames_ok = reloaded->frames.load(frames_path);
    const bool store_ok = reloaded->store.load(store_path);
    // 手工路径坏了只丢掉这份可选项, 不该让整条滑索寻路失效
    reloaded->routes.load(routes_path);
    reloaded->ok = frames_ok && store_ok;
    cached = std::move(reloaded);
    frames_stamp = frames_now;
    store_stamp = store_now;
    routes_stamp = routes_now;
    return cached;
}

double planar_distance(const navmesh::WorldPoint& a, const navmesh::WorldPoint& b)
{
    return std::hypot(b.x - a.x, b.y - a.y);
}

// 与步行规划同一口径: 只认本区、仍当墙用的禁区
bool inside_no_go(const ZiplineLegRequest& request, const navmesh::WorldPoint& point)
{
    if (request.no_go == nullptr) {
        return false;
    }
    return std::any_of(request.no_go->begin(), request.no_go->end(), [&](const VirtualNoGoDisc& disc) {
        return !disc.push_through && disc.zone_id == request.locator_zone
               && planar_distance(point, { .x = disc.x, .y = disc.y }) < disc.radius;
    });
}

// 类号集合有序, 任一边为空表示无从判断, 当作可能连通
bool may_connect(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b)
{
    if (a.empty() || b.empty()) {
        return true;
    }
    for (size_t i = 0, j = 0; i < a.size() && j < b.size();) {
        if (a[i] == b[j]) {
            return true;
        }
        if (a[i] < b[j]) {
            ++i;
        }
        else {
            ++j;
        }
    }
    return false;
}

struct SupplyPoint
{
    double x = 0.0;
    double z = 0.0;
    double radius = 0.0;
    std::array<int, 2> footprint { 1, 1 };
    std::array<int, 2> coverage_size { 0, 0 };
};

constexpr double absolute_value(double value)
{
    return value < 0.0 ? -value : value;
}

constexpr double grid_half_span(int size)
{
    return static_cast<double>((size - 1) / 2);
}

// 双方锚点各可能落在自身占地的角格上, 所以中心格判定之外再加两边的占地半跨当不确定性;
// 实测 (5, 2) 这种贴边的中继器要判成供电, 只按中心格 (4) 会漏
constexpr bool grid_areas_may_overlap(
    double delta_x,
    double delta_z,
    const std::array<int, 2>& coverage_size,
    const std::array<int, 2>& supply_footprint,
    const std::array<int, 2>& tower_footprint)
{
    const double center_reach_x = grid_half_span(coverage_size[0]) + grid_half_span(tower_footprint[0]);
    const double center_reach_z = grid_half_span(coverage_size[1]) + grid_half_span(tower_footprint[1]);
    const double anchor_uncertainty_x = grid_half_span(supply_footprint[0]) + grid_half_span(tower_footprint[0]);
    const double anchor_uncertainty_z = grid_half_span(supply_footprint[1]) + grid_half_span(tower_footprint[1]);
    return absolute_value(delta_x) <= center_reach_x + anchor_uncertainty_x
           && absolute_value(delta_z) <= center_reach_z + anchor_uncertainty_z;
}

static_assert(grid_areas_may_overlap(5.0, 2.0, { 7, 7 }, { 3, 3 }, { 3, 3 }));
static_assert(grid_areas_may_overlap(6.0, 6.0, { 7, 7 }, { 3, 3 }, { 3, 3 }));
static_assert(!grid_areas_may_overlap(0.0, 7.0, { 7, 7 }, { 3, 3 }, { 3, 3 }));

// 只量原始世界坐标的水平 x/z, 高低差不进判据
bool is_powered(const zipline::ZiplineMark& tower, const std::array<int, 2>& tower_footprint, const std::vector<SupplyPoint>& supplies)
{
    return std::any_of(supplies.begin(), supplies.end(), [&](const SupplyPoint& supply) {
        if (supply.coverage_size[0] > 0 && supply.coverage_size[1] > 0) {
            return grid_areas_may_overlap(supply.x - tower.x, supply.z - tower.z, supply.coverage_size, supply.footprint, tower_footprint);
        }
        return std::hypot(supply.x - tower.x, supply.z - tower.z) <= supply.radius;
    });
}

navmesh::WorldPoint to_world(const zipline::ZiplineNode& node)
{
    return navmesh::WorldPoint { .x = node.x, .y = node.y };
}

bool snaps_onto_tower_floor(
    const NaviParam& param,
    const std::string& locator_zone,
    const navmesh::WorldPoint& point,
    const zipline::ZiplineNode& tower)
{
    const auto snap = NavmeshSnapAt(param, locator_zone, point, kMountStandSnapRadiusPx, tower.height);
    if (!snap || snap->distance > kMountStandSnapTolPx || std::abs(snap->height - tower.height) > navmesh::kBaseNavFloorBand) {
        return false;
    }
    return true;
}

// 沿供电结构到架子的方向往外挪, 让架子重新成为离身位最近的设备
std::optional<navmesh::WorldPoint> mount_stand_point(
    const NaviParam& param,
    const std::string& locator_zone,
    const zipline::ZiplineNode& tower,
    const std::vector<navmesh::WorldPoint>& supplies)
{
    const navmesh::WorldPoint here = to_world(tower);
    const navmesh::WorldPoint* nearest = nullptr;
    double nearest_distance = kMountPoleClearPx;
    for (const navmesh::WorldPoint& supply : supplies) {
        const double distance = planar_distance(here, supply);
        if (distance < nearest_distance) {
            nearest_distance = distance;
            nearest = &supply;
        }
    }
    if (nearest == nullptr || nearest_distance < 1e-3) {
        return std::nullopt;
    }
    const navmesh::WorldPoint stand {
        .x = here.x + (here.x - nearest->x) / nearest_distance * kMountStandOffsetPx,
        .y = here.y + (here.y - nearest->y) / nearest_distance * kMountStandOffsetPx,
    };
    if (!snaps_onto_tower_floor(param, locator_zone, stand, tower)) {
        return std::nullopt;
    }
    LogDebug << "ZiplineRoute: keeping a spot clear of the power structure next to the mount tower" << VAR(tower.x) << VAR(tower.y)
             << VAR(stand.x) << VAR(stand.y) << VAR(nearest_distance);
    return stand;
}

// 沿来路方向贴到塔边: 角色先停在迎向来路的一侧, 不需要绕到塔背后再找交互提示
std::optional<navmesh::WorldPoint> mount_approach_point(
    const NaviParam& param,
    const std::string& locator_zone,
    const zipline::ZiplineNode& tower,
    const navmesh::WorldPoint& approach_from)
{
    const navmesh::WorldPoint here = to_world(tower);
    const double dx = approach_from.x - here.x;
    const double dy = approach_from.y - here.y;
    const double distance = std::hypot(dx, dy);
    if (distance < 1e-3) {
        return std::nullopt;
    }
    const navmesh::WorldPoint stand {
        .x = here.x + dx / distance * kMountStandOffsetPx,
        .y = here.y + dy / distance * kMountStandOffsetPx,
    };
    const auto snap = NavmeshSnapAt(param, locator_zone, stand, kMountStandSnapRadiusPx, tower.height);
    if (!snap || snap->distance > kMountStandSnapTolPx || std::abs(snap->height - tower.height) > navmesh::kBaseNavFloorBand) {
        return std::nullopt;
    }
    LogDebug << "ZiplineRoute: near-approach mount stand point" << VAR(tower.x) << VAR(tower.y) << VAR(stand.x) << VAR(stand.y);
    return stand;
}

// 塔的交互面不一定就在标记点上, 实测(试验园区仓储节点那根塔)真正能上索的位置落在
// 「标记点 + 半格 + 占地半跨」这组点上, 所以四个候选点沿用这个偏移: 偏移在原始世界坐标里
// 按格算再投影, 地图比例不进这里
std::vector<navmesh::WorldPoint>
    corner_spots(const zipline::ZiplineFrame& frame, const zipline::ZiplineNode& tower, const std::array<int, 2>& footprint)
{
    const double half_x = grid_half_span(footprint[0]);
    const double half_z = grid_half_span(footprint[1]);
    const std::array<double, 2> signs { 1.0, -1.0 };
    const size_t x_count = half_x > 0.0 ? signs.size() : 1;
    const size_t z_count = half_z > 0.0 ? signs.size() : 1;
    std::vector<navmesh::WorldPoint> spots;
    for (size_t xi = 0; xi < x_count; ++xi) {
        for (size_t zi = 0; zi < z_count; ++zi) {
            const zipline::ZiplineMark shifted {
                .template_id = tower.template_id,
                .level_id = tower.level_id,
                .x = tower.world_x + 0.5 + signs[xi] * half_x,
                .y = tower.world_y,
                .z = tower.world_z + 0.5 + signs[zi] * half_z,
            };
            spots.push_back(to_world(frame.project(shifted)));
        }
    }
    return spots;
}

// 起点侧/来路侧的塔边点先试, 再依次试占地的四角站位; 四角都落不到可走面时才退回塔心,
// 最后才试避让供电结构的站位. 每个站位认不到上索提示就换下一个.
std::vector<navmesh::WorldPoint> mount_spots(
    const NaviParam& param,
    const std::string& locator_zone,
    const zipline::ZiplineFrame& frame,
    const zipline::ZiplineNode& tower,
    const std::array<int, 2>& footprint,
    const navmesh::WorldPoint& approach_from,
    const navmesh::WorldPoint& leg_start,
    const std::vector<navmesh::WorldPoint>& supplies)
{
    // 日志字段仍叫 anchor, 保持既有日志分析脚本可用
    const navmesh::WorldPoint anchor = to_world(tower);
    const double toward_x = anchor.x - approach_from.x;
    const double toward_y = anchor.y - approach_from.y;
    std::vector<std::pair<double, navmesh::WorldPoint>> ranked;
    for (const navmesh::WorldPoint& spot : corner_spots(frame, tower, footprint)) {
        if (!snaps_onto_tower_floor(param, locator_zone, spot, tower)) {
            continue;
        }
        ranked.emplace_back((spot.x - anchor.x) * toward_x + (spot.y - anchor.y) * toward_y, spot);
    }
    // 来路一侧的角格优先; 同侧再按离来路的距离排, 避免先绕到塔背后
    std::stable_sort(ranked.begin(), ranked.end(), [&approach_from](const auto& lhs, const auto& rhs) {
        if (lhs.first != rhs.first) {
            return lhs.first < rhs.first;
        }
        return planar_distance(lhs.second, approach_from) < planar_distance(rhs.second, approach_from);
    });

    std::vector<navmesh::WorldPoint> spots;
    const auto add_unique = [&spots](const navmesh::WorldPoint& spot) {
        const bool duplicate = std::any_of(spots.begin(), spots.end(), [&spot](const navmesh::WorldPoint& existing) {
            return planar_distance(existing, spot) < 0.1;
        });
        if (!duplicate) {
            spots.push_back(spot);
        }
    };
    // 首位是"角色这一侧"的塔边点: 沿起点 → 塔心方向贴到塔边, 从那侧上索不用先绕到塔背面.
    if (const std::optional<navmesh::WorldPoint> start_side = mount_approach_point(param, locator_zone, tower, leg_start)) {
        add_unique(*start_side);
    }
    if (const std::optional<navmesh::WorldPoint> approach_spot = mount_approach_point(param, locator_zone, tower, approach_from)) {
        add_unique(*approach_spot);
    }
    for (const auto& entry : ranked) {
        add_unique(entry.second);
    }
    if (ranked.empty()) {
        add_unique(anchor);
    }
    if (const std::optional<navmesh::WorldPoint> stand = mount_stand_point(param, locator_zone, tower, supplies)) {
        add_unique(*stand);
    }
    LogDebug << "ZiplineRoute: stand points to try at the mount tower" << VAR(spots.size()) << VAR(anchor.x) << VAR(anchor.y)
             << VAR(leg_start.x) << VAR(leg_start.y) << VAR(approach_from.x) << VAR(approach_from.y);
    return spots;
}

// 森空岛 saveMarks.pos 会随朝向落在 3x3 架子的某个角格上, 直接用锚点距离会把索长算大:
// 两边各退掉半个占地才是两根架子的最小可能中心距离; 高度差不做这个偏移.
// 现场例子: 锚点 112.33 < 目标 110 上限 → 最小可能 109.55, 实际有索 (试验园区裴令容线).
constexpr double minimum_possible_world_span_squared(
    double anchor_delta_x,
    double delta_y,
    double anchor_delta_z,
    const std::array<int, 2>& footprint_a,
    const std::array<int, 2>& footprint_b)
{
    const double uncertainty_x = grid_half_span(footprint_a[0]) + grid_half_span(footprint_b[0]);
    const double uncertainty_z = grid_half_span(footprint_a[1]) + grid_half_span(footprint_b[1]);
    const double dx = std::max(absolute_value(anchor_delta_x) - uncertainty_x, 0.0);
    const double dz = std::max(absolute_value(anchor_delta_z) - uncertainty_z, 0.0);
    return dx * dx + delta_y * delta_y + dz * dz;
}

// BaseNavRouteResult::cost 是搜索代价, 和几何长度不能混用
double polyline_length(const navmesh::WorldPath& path)
{
    double total = 0.0;
    for (size_t i = 0; i + 1 < path.points.size(); ++i) {
        total += planar_distance(path.points[i], path.points[i + 1]);
    }
    return total;
}

constexpr size_t kNoTower = std::numeric_limits<size_t>::max();

// 中段架子到索线的三维垂距在此以内时, 这条直索算被它拦下
constexpr double kRopeInterceptLateralWu = 15.0;

// 中段架子与索线的竖直落差超过此值时不算拦路
constexpr double kRopeInterceptDropWu = 11.5;

// 绳端在塔底上方的高度, 判索撞不撞地要按抬升后的两端连线量
constexpr double kRopeEndHeightWu = 5.72;

navmesh::OccluderPoint tower_base_point(const zipline::ZiplineNode& node)
{
    return navmesh::OccluderPoint { .x = node.world_x, .y = node.world_y, .z = node.world_z };
}

// 从塔落地后的地面高度起算, 记录里的塔底是整数格高, 差几厘米就会判错贴着梁底过的绳
std::vector<navmesh::OccluderPoint> rope_end_points(const std::vector<navmesh::OccluderPoint>& bases, const std::vector<double>& grounds)
{
    std::vector<navmesh::OccluderPoint> ends;
    for (size_t k = 0; k < bases.size(); ++k) {
        ends.push_back(navmesh::OccluderPoint { .x = bases[k].x, .y = grounds[k] + kRopeEndHeightWu, .z = bases[k].z });
    }
    return ends;
}

struct RopeCandidate
{
    size_t a = 0;
    size_t b = 0;
    NavmeshAirLine line;
};

struct InterceptedHop
{
    size_t to = 0;
    size_t interceptor = 0;
};

struct RopeInterceptors
{
    size_t near_from = 0;
    size_t near_to = 0;
    double lateral = 0.0;
};

// certain 是 all 的子集, 要求连线不撞实体, 被拦的直索还要过 drop_intercepted_from_certain, 不成立只降档不删边
struct ZipLinkGraph
{
    std::vector<std::vector<size_t>> all;
    std::vector<std::vector<size_t>> certain;
    std::vector<std::vector<InterceptedHop>> intercepted;
    // 还要问遮挡体才能进 certain 的边
    std::vector<RopeCandidate> ropes;
};

void erase_target(std::vector<size_t>* outgoing, size_t target)
{
    outgoing->erase(std::remove(outgoing->begin(), outgoing->end(), target), outgoing->end());
}

void drop_edge(std::vector<std::vector<size_t>>* links, size_t a, size_t b)
{
    erase_target(&(*links)[a], b);
    erase_target(&(*links)[b], a);
}

// 返回离两端最近的拦路架和到索线的垂距, nodes 须已做过通电筛选
std::optional<RopeInterceptors> rope_intercepted(
    const std::vector<zipline::ZiplineNode>& nodes,
    const std::vector<size_t>& node_record,
    size_t from,
    size_t to,
    const std::vector<double>& span_limit,
    const std::vector<std::array<int, 2>>& footprints)
{
    const double dx = nodes[to].world_x - nodes[from].world_x;
    const double dy = nodes[to].world_y - nodes[from].world_y;
    const double dz = nodes[to].world_z - nodes[from].world_z;
    const double span = std::hypot(dx, dy, dz);
    if (span <= 2.0 * kRopeInterceptLateralWu) {
        return std::nullopt;
    }
    const double planar_squared = dx * dx + dz * dz;
    RopeInterceptors found;
    double near_from_along = span;
    double near_to_along = 0.0;
    for (size_t k = 0; k < nodes.size(); ++k) {
        if (k == from || k == to || node_record[k] != node_record[from]) {
            continue;
        }
        const double offset_x = nodes[k].world_x - nodes[from].world_x;
        const double offset_y = nodes[k].world_y - nodes[from].world_y;
        const double offset_z = nodes[k].world_z - nodes[from].world_z;
        const double along = (offset_x * dx + offset_y * dy + offset_z * dz) / span;
        if (along <= kRopeInterceptLateralWu || along >= span - kRopeInterceptLateralWu) {
            continue;
        }
        const double lateral_x = offset_x - dx * along / span;
        const double lateral_y = offset_y - dy * along / span;
        const double lateral_z = offset_z - dz * along / span;
        const double lateral = std::hypot(lateral_x, lateral_y, lateral_z);
        if (lateral > kRopeInterceptLateralWu) {
            continue;
        }
        if (planar_squared > 0.0) {
            const double drop = offset_y - dy * (offset_x * dx + offset_z * dz) / planar_squared;
            if (std::abs(drop) > kRopeInterceptDropWu) {
                continue;
            }
        }
        const double limit = std::min(span_limit[from], span_limit[k]);
        if (minimum_possible_world_span_squared(offset_x, offset_y, offset_z, footprints[from], footprints[k]) > limit * limit) {
            continue;
        }
        if (along < near_from_along) {
            near_from_along = along;
            found.near_from = k;
            found.lateral = lateral;
        }
        if (along > near_to_along) {
            near_to_along = along;
            found.near_to = k;
        }
    }
    if (near_from_along >= span) {
        return std::nullopt;
    }
    return found;
}

ZipLinkGraph build_links(
    const std::vector<zipline::ZiplineNode>& nodes,
    const std::vector<size_t>& node_record,
    const std::vector<double>& span_limit,
    const std::vector<std::array<int, 2>>& footprints,
    const std::vector<navmesh::OccluderPoint>& rope_ends)
{
    ZipLinkGraph graph;
    graph.all.resize(nodes.size());
    graph.certain.resize(nodes.size());
    graph.intercepted.resize(nodes.size());
    std::vector<double> intercepted_lateral;
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (span_limit[i] <= 0.0) {
            continue;
        }
        for (size_t j = i + 1; j < nodes.size(); ++j) {
            if (node_record[i] != node_record[j] || span_limit[j] <= 0.0) {
                continue;
            }
            const double limit = std::min(span_limit[i], span_limit[j]);
            const double span_squared = minimum_possible_world_span_squared(
                nodes[j].world_x - nodes[i].world_x,
                nodes[j].world_y - nodes[i].world_y,
                nodes[j].world_z - nodes[i].world_z,
                footprints[i],
                footprints[j]);
            if (span_squared > limit * limit) {
                continue;
            }
            graph.all[i].push_back(j);
            graph.all[j].push_back(i);
            if (const std::optional<RopeInterceptors> stop = rope_intercepted(nodes, node_record, i, j, span_limit, footprints)) {
                intercepted_lateral.push_back(stop->lateral);
                graph.intercepted[i].push_back(InterceptedHop { .to = j, .interceptor = stop->near_from });
                graph.intercepted[j].push_back(InterceptedHop { .to = i, .interceptor = stop->near_to });
            }
            graph.ropes.push_back(RopeCandidate { .a = i, .b = j, .line = NavmeshAirLine { .a = rope_ends[i], .b = rope_ends[j] } });
        }
    }
    if (!intercepted_lateral.empty()) {
        LogDebug << "ZiplineRoute: straight ropes intercepted by another tower." << VAR(intercepted_lateral);
    }
    return graph;
}

// 到不了的留 infinity, 边权每跳含一次换乘开销, 链头那次由调用方减回去
void solve_zip_chains(
    const std::vector<zipline::ZiplineNode>& nodes,
    const std::vector<std::vector<size_t>>& links,
    const std::vector<std::vector<InterceptedHop>>& intercepted,
    const zipline::ZiplineCostModel& cost,
    size_t source,
    std::vector<double>* dist,
    std::vector<size_t>* prev)
{
    dist->assign(nodes.size(), std::numeric_limits<double>::infinity());
    prev->assign(nodes.size(), kNoTower);
    (*dist)[source] = 0.0;

    using Entry = std::pair<double, size_t>;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> queue;
    queue.emplace(0.0, source);
    while (!queue.empty()) {
        const auto [reached_at, at] = queue.top();
        queue.pop();
        if (reached_at > (*dist)[at]) {
            continue;
        }
        for (const size_t next : links[at]) {
            // 代价用像素距离, 要和 navmesh 路径长度相加比较
            double hop = planar_distance(to_world(nodes[at]), to_world(nodes[next])) * cost.speed_ratio + cost.transfer_penalty;
            if (std::ranges::find(intercepted[at], next, &InterceptedHop::to) != intercepted[at].end()) {
                hop += cost.transfer_penalty;
            }
            if (reached_at + hop >= (*dist)[next]) {
                continue;
            }
            (*dist)[next] = reached_at + hop;
            (*prev)[next] = at;
            queue.emplace((*dist)[next], next);
        }
    }
}

struct PlannedLeg
{
    navmesh::WorldPath path;
    double length = 0.0;
    NavmeshRouteDiagnostic diagnostic;
};

std::optional<PlannedLeg> to_planned_leg(const std::optional<navmesh::BaseNavRouteResult>& route, NavmeshRouteDiagnostic diagnostic)
{
    if (!route || !navmesh::RouteSucceeded(*route)) {
        return std::nullopt;
    }
    return PlannedLeg {
        .path = route->path,
        .length = polyline_length(route->path),
        .diagnostic = std::move(diagnostic),
    };
}

enum class LegLookup
{
    Planned,
    Unplannable,
    OutOfBudget,
};

// 接近段和离开段两个缓存共用
struct LegBudget
{
    size_t remaining = kMaxExtraPlans;
};

enum class LegSide
{
    Approach,
    Departure,
};

// 缓存里存 nullopt 表示这段规划不出来, 下次不必再试
struct LegCache
{
    LegSide side = LegSide::Approach;
    std::unordered_map<size_t, std::optional<PlannedLeg>> legs;
};

struct PlanInputs
{
    const NaviParam& param;
    const ZiplineLegRequest& request;
    const zipline::ZiplineFrames& frames;
    const zipline::ZiplineFrame& frame;
    const zipline::ZiplineCostModel& cost;
    double gain_threshold = 0.0;
};

struct TowerSites
{
    std::vector<zipline::ZiplineNode> nodes;
    // 每根架子来自哪份记录, 不同记录的架子之间挂不上索
    std::vector<size_t> node_record;
    // 像素平面坐标, 通电判定另用世界坐标
    std::vector<navmesh::WorldPoint> supply_points;
    bool outdated = false;
    std::vector<navmesh::WorldPoint> spots;
    std::vector<size_t> spot_tower;
    std::vector<std::vector<size_t>> tower_spots;
    std::vector<std::vector<size_t>> board_spots;
    std::vector<std::vector<size_t>> land_spots;
    std::vector<double> lb_from_start;
    std::vector<double> lb_to_goal;
};

TowerSites collect_powered_towers(const NaviParam& param, const ZiplineData& data, const zipline::ZiplineFrame& frame)
{
    const bool require_power = data.frames.hasPowerSources();

    std::vector<zipline::ZiplineNode> nodes;
    std::vector<size_t> node_record;
    std::vector<navmesh::WorldPoint> supply_points;
    bool outdated = false;
    size_t unpowered = 0;
    const std::vector<zipline::ZiplineMapRecord>& records = data.store.maps();
    for (size_t record_index = 0; record_index < records.size(); ++record_index) {
        const zipline::ZiplineMapRecord& record = records[record_index];
        if (record.account_id != param.zipline_account_id) {
            continue;
        }
        if (!frame.map_id.empty() && record.map_id != frame.map_id) {
            continue;
        }
        // fetched_at 固定为 ISO8601 UTC, 字典序即时间序
        if (record.fetched_at < kCenterPosSince) {
            LogDebug << "ZiplineRoute: record imported before the center-position change" << VAR(record.map_id) << VAR(record.fetched_at);
            outdated = true;
        }

        std::vector<SupplyPoint> supplies;
        for (const auto& mark : record.marks) {
            const zipline::ZiplinePowerSource* source = data.frames.powerSource(mark.template_id);
            if (source != nullptr) {
                supplies.push_back(
                    SupplyPoint {
                        .x = mark.x,
                        .z = mark.z,
                        .radius = source->radius,
                        .footprint = source->footprint,
                        .coverage_size = source->coverage_size,
                    });
                supply_points.push_back(to_world(frame.project(mark)));
            }
        }
        if (require_power && supplies.empty()) {
            LogWarn << "ZiplineRoute: no power structures on record, every zipline here counts as unpowered" << VAR(record.map_id);
        }

        for (const auto& mark : record.marks) {
            if (!frame.accepts(mark)) {
                continue;
            }
            if (require_power && !is_powered(mark, data.frames.footprint(mark.template_id), supplies)) {
                ++unpowered;
                continue;
            }
            nodes.push_back(frame.project(mark));
            node_record.push_back(record_index);
        }
    }
    if (unpowered != 0) {
        LogDebug << "ZiplineRoute: left out the ziplines no power reaches" << VAR(unpowered) << VAR(nodes.size());
    }
    return TowerSites {
        .nodes = std::move(nodes),
        .node_record = std::move(node_record),
        .supply_points = std::move(supply_points),
        .outdated = outdated,
    };
}

// 平面距离和高度都要判, 可走面会在同一平面坐标上摞好几层
void find_boarding_spots(TowerSites* sites, const PlanInputs& in)
{
    sites->tower_spots.resize(sites->nodes.size());
    size_t out_of_reach = 0;
    size_t wrong_floor = 0;
    for (size_t i = 0; i < sites->nodes.size(); ++i) {
        const zipline::ZiplineNode& node = sites->nodes[i];
        const navmesh::WorldPoint point = to_world(node);
        const auto snap = NavmeshSnapAt(in.param, in.request.locator_zone, point, in.cost.reach_radius, node.height);
        if (!snap || snap->distance > in.cost.reach_radius) {
            ++out_of_reach;
            continue;
        }
        if (std::abs(snap->height - node.height) > navmesh::kBaseNavFloorBand) {
            ++wrong_floor;
            continue;
        }
        sites->tower_spots[i].push_back(sites->spots.size());
        sites->spots.push_back(point);
        sites->spot_tower.push_back(i);
    }
    if (out_of_reach != 0 || wrong_floor != 0) {
        LogDebug << "ZiplineRoute: these ziplines can be ridden through but not boarded" << VAR(out_of_reach) << VAR(wrong_floor)
                 << VAR_AS(nodes.size(), sites->nodes.size());
    }
}

void split_by_region(TowerSites* sites, const PlanInputs& in)
{
    std::vector<navmesh::WorldPoint> probes = sites->spots;
    probes.push_back(in.request.start);
    probes.push_back(in.request.goal);
    const std::vector<std::vector<uint32_t>> regions = NavmeshRegionsNear(in.param, in.request.locator_zone, probes);
    const std::vector<uint32_t>& start_regions = regions[sites->spots.size()];
    const std::vector<uint32_t>& goal_regions = regions[sites->spots.size() + 1];
    sites->board_spots.resize(sites->nodes.size());
    sites->land_spots.resize(sites->nodes.size());
    size_t cut_off = 0;
    for (size_t i = 0; i < sites->nodes.size(); ++i) {
        for (const size_t spot : sites->tower_spots[i]) {
            if (may_connect(regions[spot], start_regions)) {
                sites->board_spots[i].push_back(spot);
            }
            if (may_connect(regions[spot], goal_regions)) {
                sites->land_spots[i].push_back(spot);
            }
        }
        if (!sites->tower_spots[i].empty() && sites->board_spots[i].empty() && sites->land_spots[i].empty()) {
            ++cut_off;
        }
    }
    if (cut_off != 0) {
        LogDebug << "ZiplineRoute: these ziplines share no walkable ground with either end" << VAR(cut_off)
                 << VAR_AS(nodes.size(), sites->nodes.size());
    }
}

// 上不去的架子只取消上索资格, 仍可当落点
void drop_unboardable(TowerSites* sites, const NaviParam& param)
{
    size_t unboardable = 0;
    for (const ZiplineHopRecord& entry : param.zipline_ledger) {
        if (entry.outcome != HopOutcome::Unboardable) {
            continue;
        }
        for (size_t i = 0; i < sites->nodes.size(); ++i) {
            if (!sites->board_spots[i].empty() && SameTower(ToNodeRef(sites->nodes[i]), entry.plan.mount)) {
                sites->board_spots[i].clear();
                ++unboardable;
            }
        }
    }
    if (unboardable != 0) {
        LogInfo << "ZiplineRoute: left out the towers the runtime never managed to board." << VAR(unboardable)
                << VAR_AS(nodes.size(), sites->nodes.size());
    }
}

void board_only_at(TowerSites* sites, const ZiplineNodeRef& tower, const navmesh::WorldPoint& start)
{
    for (size_t i = 0; i < sites->nodes.size(); ++i) {
        sites->board_spots[i].clear();
        if (SameTower(ToNodeRef(sites->nodes[i]), tower)) {
            sites->board_spots[i].push_back(sites->spots.size());
            sites->spots.push_back(start);
            sites->spot_tower.push_back(i);
        }
    }
}

bool none_usable(const std::vector<std::vector<size_t>>& per_tower)
{
    return std::all_of(per_tower.begin(), per_tower.end(), [](const std::vector<size_t>& v) { return v.empty(); });
}

void walk_bounds(TowerSites* sites, const PlanInputs& in)
{
    sites->lb_from_start.assign(sites->nodes.size(), std::numeric_limits<double>::infinity());
    sites->lb_to_goal.assign(sites->nodes.size(), std::numeric_limits<double>::infinity());
    for (size_t i = 0; i < sites->nodes.size(); ++i) {
        for (const size_t spot : sites->board_spots[i]) {
            sites->lb_from_start[i] = std::min(sites->lb_from_start[i], planar_distance(in.request.start, sites->spots[spot]));
        }
        for (const size_t spot : sites->land_spots[i]) {
            sites->lb_to_goal[i] = std::min(sites->lb_to_goal[i], planar_distance(sites->spots[spot], in.request.goal));
        }
    }
}

bool linked(const std::vector<std::vector<size_t>>& links, size_t a, size_t b)
{
    return std::ranges::find(links[a], b) != links[a].end();
}

void drop_intercepted_from_certain(ZipLinkGraph* graph, const std::vector<std::vector<size_t>>& certain_before_bans)
{
    bool dropped = true;
    while (dropped) {
        dropped = false;
        for (size_t from = 0; from < graph->intercepted.size(); ++from) {
            for (const InterceptedHop& hop : graph->intercepted[from]) {
                const bool rides_two_hops = linked(certain_before_bans, from, hop.interceptor);
                const bool stranded_at_interceptor = !linked(graph->certain, hop.interceptor, hop.to);
                if (linked(graph->certain, from, hop.to) && (rides_two_hops || stranded_at_interceptor)) {
                    erase_target(&graph->certain[from], hop.to);
                    dropped = true;
                }
            }
        }
    }
}

ZipLinkGraph build_rope_graph(const PlanInputs& in, const TowerSites& sites)
{
    // 未登记的架子类型索长上限为 0, 不参与配对
    std::vector<double> span_limit(sites.nodes.size());
    std::vector<std::array<int, 2>> footprints(sites.nodes.size());
    std::vector<navmesh::OccluderPoint> tower_bases(sites.nodes.size());
    for (size_t i = 0; i < sites.nodes.size(); ++i) {
        span_limit[i] = in.frames.maxSpan(sites.nodes[i].template_id);
        footprints[i] = in.frames.footprint(sites.nodes[i].template_id);
        tower_bases[i] = tower_base_point(sites.nodes[i]);
    }
    const std::vector<double> grounds = NavmeshGroundHeights(in.param, in.request.locator_zone, tower_bases);
    ZipLinkGraph graph = build_links(sites.nodes, sites.node_record, span_limit, footprints, rope_end_points(tower_bases, grounds));

    std::vector<NavmeshAirLine> lines;
    lines.reserve(graph.ropes.size());
    for (const RopeCandidate& rope : graph.ropes) {
        lines.push_back(rope.line);
    }
    const std::vector<std::optional<navmesh::OccluderHit>> blocks = NavmeshLineBlocks(in.param, in.request.locator_zone, lines);
    std::vector<double> demoted_first_hits;
    for (size_t index = 0; index < graph.ropes.size(); ++index) {
        const RopeCandidate& rope = graph.ropes[index];
        if (!blocks[index]) {
            graph.certain[rope.a].push_back(rope.b);
            graph.certain[rope.b].push_back(rope.a);
            continue;
        }
        const NavmeshAirLine& line = rope.line;
        demoted_first_hits.push_back(blocks[index]->s * std::hypot(line.b.x - line.a.x, line.b.y - line.a.y, line.b.z - line.a.z));
    }
    if (!demoted_first_hits.empty()) {
        LogDebug << "ZiplineRoute: demoted the ropes blocked by solids." << VAR(demoted_first_hits) << VAR(graph.ropes.size());
    }
    return graph;
}

// 索不分上下行, 失败的跳两个方向一起封
void ban_failed_hops(ZipLinkGraph* graph, const NaviParam& param, const std::vector<zipline::ZiplineNode>& nodes)
{
    if (param.zipline_ledger.empty()) {
        return;
    }
    const auto near_tower = [&nodes](size_t tower, const ZiplineNodeRef& ref) {
        return std::hypot(nodes[tower].x - ref.x, nodes[tower].y - ref.y) <= kZiplineHopBanMatchWu;
    };
    std::vector<std::pair<size_t, size_t>> banned;
    for (size_t i = 0; i < graph->all.size(); ++i) {
        for (const size_t j : graph->all[i]) {
            if (j <= i) {
                continue;
            }
            int32_t aim_failures = 0;
            for (const ZiplineHopRecord& entry : param.zipline_ledger) {
                const bool rope_failure = IsZiplineRopeFailure(entry.outcome);
                if (!rope_failure && entry.outcome != HopOutcome::AimFailed) {
                    continue;
                }
                const ZiplineNodeRef& from = entry.plan.mount;
                const ZiplineNodeRef& to = entry.plan.landing;
                if (!((near_tower(i, from) && near_tower(j, to)) || (near_tower(i, to) && near_tower(j, from)))) {
                    continue;
                }
                if (rope_failure || ++aim_failures >= kZiplineAimFailBanCount) {
                    banned.emplace_back(i, j);
                    break;
                }
            }
        }
    }
    for (const auto& [a, b] : banned) {
        drop_edge(&graph->all, a, b);
        drop_edge(&graph->certain, a, b);
    }
    LogInfo << "ZiplineRoute: dropped the hops the runtime already gave up on." << VAR(param.zipline_ledger.size()) << VAR(banned.size());
}

struct Candidate
{
    size_t mount = 0;
    size_t dismount = 0;
    // 含上索和沿途每次换乘
    double zip_cost = 0.0;
    double lower_bound = 0.0;
    // 链解自确定边子图, 还原链和列举备选架子须用同一张图
    bool certain = false;
};

void offer_candidate(
    std::vector<Candidate>* candidates,
    const PlanInputs& in,
    const TowerSites& sites,
    size_t mount,
    size_t dismount,
    double chain,
    bool certain)
{
    if (!std::isfinite(chain)) {
        return;
    }
    const double zip_cost = in.cost.mount_penalty - in.cost.transfer_penalty + chain;
    const double lower_bound = sites.lb_from_start[mount] + zip_cost + sites.lb_to_goal[dismount];
    if (lower_bound >= in.gain_threshold) {
        return;
    }
    candidates->push_back(
        Candidate { .mount = mount, .dismount = dismount, .zip_cost = zip_cost, .lower_bound = lower_bound, .certain = certain });
}

// 按下界升序, LegPicker 靠这个顺序剪枝
std::vector<Candidate> collect_candidates(const PlanInputs& in, const TowerSites& sites, const ZipLinkGraph& graph)
{
    std::vector<Candidate> candidates;
    std::vector<double> chain_cost;
    std::vector<size_t> chain_prev;
    std::vector<double> certain_cost;
    std::vector<size_t> certain_prev;
    for (size_t i = 0; i < sites.nodes.size(); ++i) {
        if (sites.board_spots[i].empty() || graph.all[i].empty() || sites.lb_from_start[i] + in.cost.mount_penalty >= in.gain_threshold) {
            continue;
        }

        solve_zip_chains(sites.nodes, graph.certain, graph.intercepted, in.cost, i, &certain_cost, &certain_prev);
        solve_zip_chains(sites.nodes, graph.all, graph.intercepted, in.cost, i, &chain_cost, &chain_prev);
        for (size_t j = 0; j < sites.nodes.size(); ++j) {
            if (j == i || sites.land_spots[j].empty()) {
                continue;
            }
            offer_candidate(&candidates, in, sites, i, j, certain_cost[j], true);
            if (chain_cost[j] < certain_cost[j]) {
                offer_candidate(&candidates, in, sites, i, j, chain_cost[j], false);
            }
        }
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        return a.lower_bound < b.lower_bound;
    });
    return candidates;
}

std::optional<PlannedLeg> plan_approach(const PlanInputs& in, const TowerSites& sites, size_t spot)
{
    if (in.request.start_tower) {
        return PlannedLeg { .path = navmesh::WorldPath { .points = { in.request.start } } };
    }
    NavmeshRouteDiagnostic diagnostic;
    auto route = PlanNavmeshRoute(
        in.param,
        in.request.locator_zone,
        {
            .start = in.request.start,
            .start_floor_y = in.request.start_floor_y,
            .start_deck_y = in.request.start_deck_y,
            .goal = sites.spots[spot],
            .goal_deck_y = sites.nodes[sites.spot_tower[spot]].height,
            .zone_floor_y = in.request.zone_floor_y,
        },
        in.request.capture_diagnostics ? &diagnostic : nullptr,
        in.request.no_go);
    return to_planned_leg(route, std::move(diagnostic));
}

std::optional<PlannedLeg> plan_departure(const PlanInputs& in, const TowerSites& sites, size_t spot)
{
    NavmeshRouteDiagnostic diagnostic;
    auto route = PlanNavmeshRoute(
        in.param,
        in.request.locator_zone,
        {
            .start = sites.spots[spot],
            .start_floor_y = sites.nodes[sites.spot_tower[spot]].height,
            .goal = in.request.goal,
            .goal_floor_y = in.request.goal_floor_y,
            .goal_deck_y = in.request.goal_deck_y,
            .zone_floor_y = in.request.zone_floor_y,
        },
        in.request.capture_diagnostics ? &diagnostic : nullptr,
        in.request.no_go);
    return to_planned_leg(route, std::move(diagnostic));
}

std::optional<PlannedLeg> plan_leg(const PlanInputs& in, const TowerSites& sites, LegSide side, size_t spot)
{
    switch (side) {
    case LegSide::Approach:
        return plan_approach(in, sites, spot);
    case LegSide::Departure:
        return plan_departure(in, sites, spot);
    }
    return std::nullopt;
}

// 返回 Planned 时 *leg 指向缓存里的结果
LegLookup
    cached_leg(LegCache* cache, LegBudget* budget, const PlanInputs& in, const TowerSites& sites, size_t index, const PlannedLeg** leg)
{
    auto it = cache->legs.find(index);
    if (it == cache->legs.end()) {
        if (budget->remaining == 0) {
            return LegLookup::OutOfBudget;
        }
        --budget->remaining;
        it = cache->legs.emplace(index, plan_leg(in, sites, cache->side, index)).first;
    }
    if (!it->second) {
        return LegLookup::Unplannable;
    }
    *leg = &*it->second;
    return LegLookup::Planned;
}

// 规划通一个站点或预算用完就停
LegLookup first_leg(
    LegCache* cache,
    LegBudget* budget,
    const PlanInputs& in,
    const TowerSites& sites,
    const std::vector<size_t>& spots,
    const PlannedLeg** leg)
{
    LegLookup lookup = LegLookup::OutOfBudget;
    for (const size_t spot : spots) {
        lookup = cached_leg(cache, budget, in, sites, spot, leg);
        if (lookup != LegLookup::Unplannable) {
            break;
        }
    }
    return lookup;
}

// 角色已经站在链上某根塔上时(纠错回程、E 多跳落到链上), 走完的那几跳不用再规划:
// 走过的那几跳可能已经被运行记录封了索, 从链首重规划会把整条保存路径作废
size_t snapped_chain_entry(const PlanInputs& in, const std::vector<zipline::ZiplineNode>& nodes, const std::vector<size_t>& chain)
{
    // 有塔面高度时用运行时同一套「站在这根塔上」的判定圈; 没有高度信息时只认几乎压在塔心上的点
    const double snap_radius = in.request.start_deck_y ? kZiplineLandingBandWu : kZiplineTowerIdentityWu;
    size_t entry = 0;
    double nearest = snap_radius;
    for (size_t index = 0; index < chain.size(); ++index) {
        const zipline::ZiplineNode& tower = nodes[chain[index]];
        if (in.request.start_deck_y && std::abs(*in.request.start_deck_y - tower.height) > kZiplineTowerIdentityWu) {
            continue;
        }
        const double distance = std::hypot(tower.x - in.request.start.x, tower.y - in.request.start.y);
        if (distance <= nearest) {
            nearest = distance;
            entry = index;
        }
    }
    return entry;
}

// entry 是这次从保存路径的第几根塔开始乘, 前面那几跳按已经走完处理
std::optional<ZiplineRoute> plan_edited_chain(
    const PlanInputs& in,
    const TowerSites& sites,
    const ZipLinkGraph& graph,
    const zipline::ZiplineSavedRoute& saved,
    const std::vector<size_t>& chain,
    size_t entry)
{
    const std::vector<zipline::ZiplineNode>& nodes = sites.nodes;
    if (entry + 1 >= chain.size()) {
        // 站在链尾, 没有还能乘的跳
        LogWarn << "ZiplineRoute: the edited path has no hop left from where we stand." << VAR(entry) << VAR(chain.size())
                << VAR(nodes[chain[entry]].x) << VAR(nodes[chain[entry]].y);
        return std::nullopt;
    }

    for (size_t hop = entry; hop + 1 < chain.size(); ++hop) {
        if (chain[hop] == chain[hop + 1]) {
            LogWarn << "ZiplineRoute: the edited path visits the same tower twice in a row." << VAR(hop);
            return std::nullopt;
        }
        // 失败过的跳两个方向都已从图里封掉, 这里只查边还在不在
        const std::vector<size_t>& links = graph.all[chain[hop]];
        if (std::find(links.begin(), links.end(), chain[hop + 1]) == links.end()) {
            LogWarn << "ZiplineRoute: the edited path contains a hop the records cannot connect." << VAR(hop)
                    << VAR(nodes[chain[hop]].x) << VAR(nodes[chain[hop]].y) << VAR(nodes[chain[hop + 1]].x)
                    << VAR(nodes[chain[hop + 1]].y);
            return std::nullopt;
        }
    }
    if (sites.board_spots[chain[entry]].empty() || sites.land_spots[chain.back()].empty()) {
        LogWarn << "ZiplineRoute: the edited path starts or ends on a tower unreachable from this leg."
                << VAR(nodes[chain[entry]].x) << VAR(nodes[chain[entry]].y) << VAR(nodes[chain.back()].x)
                << VAR(nodes[chain.back()].y);
        return std::nullopt;
    }

    // 手工路径失败不占自动搜索的预算, 否则一条过期的编辑会让正常回退也搜不出东西
    LegBudget budget;
    LegCache approach_cache { .side = LegSide::Approach };
    LegCache departure_cache { .side = LegSide::Departure };

    const PlannedLeg* approach = nullptr;
    if (first_leg(&approach_cache, &budget, in, sites, sites.board_spots[chain[entry]], &approach) != LegLookup::Planned) {
        LogWarn << "ZiplineRoute: cannot walk to the first tower of the edited path." << VAR(nodes[chain[entry]].x)
                << VAR(nodes[chain[entry]].y);
        return std::nullopt;
    }
    const PlannedLeg* departure = nullptr;
    if (first_leg(&departure_cache, &budget, in, sites, sites.land_spots[chain.back()], &departure) != LegLookup::Planned) {
        LogWarn << "ZiplineRoute: cannot walk from the last tower of the edited path to the goal."
                << VAR(nodes[chain.back()].x) << VAR(nodes[chain.back()].y) << VAR(in.request.goal.x) << VAR(in.request.goal.y);
        return std::nullopt;
    }

    ZiplineRoute route {
        .approach = approach->path,
        .departure = departure->path,
    };
    // 保存的路径是用户的明确选择, 不跟步行比成本. departure 的小落差交给 A* 的
    // drop 处理; 其余情况按 A* 的换层/楼梯走, 不再按方向清空高度.
    const double approach_length = approach->length;
    const double departure_length = departure->length;
    double zip_cost = in.cost.mount_penalty - in.cost.transfer_penalty;
    for (size_t hop = entry; hop + 1 < chain.size(); ++hop) {
        zip_cost += planar_distance(to_world(nodes[chain[hop]]), to_world(nodes[chain[hop + 1]])) * in.cost.speed_ratio
                    + in.cost.transfer_penalty;
    }
    route.cost = approach_length + zip_cost + departure_length;
    // index 是链上的位置, 塔本身还要过一遍 chain, 否则拿到的永远是记录里的前几根塔
    for (size_t index = entry; index < chain.size(); ++index) {
        route.towers.push_back(nodes[chain[index]]);
    }
    // e_hops 与跳一一对应, 截掉前面已经走过的那几跳
    for (size_t hop = entry; hop < saved.e_hops.size(); ++hop) {
        route.e_hops.push_back(saved.e_hops[hop]);
    }
    route.e_hops.resize(route.towers.size() - 1, false);
    route.hop_alternates.resize(route.towers.size() - 1);
    route.hop_bystanders.resize(route.towers.size() - 1);
    for (size_t hop = entry; hop + 1 < chain.size(); ++hop) {
        for (const size_t other : graph.all[chain[hop]]) {
            if (other != chain[hop + 1]) {
                route.hop_alternates[hop - entry].push_back(nodes[other]);
            }
        }
        // 与自动选择那条路一致: 手工链也可能落在这根架子的别的索上, 运行时按 bystanders 认出落点
        std::vector<zipline::ZiplineNode> bystanders;
        for (const size_t other : graph.all[chain[hop]]) {
            if (other != chain[hop + 1] && !linked(graph.all, chain[hop], other)) {
                bystanders.push_back(nodes[other]);
            }
        }
        const std::vector<InterceptedHop>& intercepted = graph.intercepted[chain[hop]];
        const auto stop = std::ranges::find(intercepted, chain[hop + 1], &InterceptedHop::to);
        if (stop != intercepted.end() && !linked(graph.all, chain[hop], stop->interceptor)) {
            bystanders.push_back(nodes[stop->interceptor]);
        }
        route.hop_bystanders[hop - entry] = std::move(bystanders);
    }
    if (in.request.capture_diagnostics) {
        route.diagnostics.push_back(approach->diagnostic);
        route.diagnostics.push_back(departure->diagnostic);
    }
    const navmesh::WorldPoint& approach_from =
        route.approach.points.size() >= 2 ? route.approach.points[route.approach.points.size() - 2] : in.request.start;
    route.mount_spots = mount_spots(
        in.param,
        in.request.locator_zone,
        in.frame,
        route.towers.front(),
        in.frames.footprint(route.towers.front().template_id),
        approach_from,
        in.request.start,
        sites.supply_points);
    // 沿用自动选择那条日志的字段名, 日志分析工具才能照常还原这次滑索方案
    LogInfo << "ZiplineRoute: picked the edited path." << VAR(route.cost) << VAR(route.towers.size()) << VAR(entry)
            << VAR(route.towers.front().x) << VAR(route.towers.front().y) << VAR(route.towers.back().x)
            << VAR(route.towers.back().y);
    return route;
}

// 手工路径只认 (区, 终点) 与账号, 起点由本次实际位置决定
std::optional<ZiplineRoute> plan_edited_path(
    const PlanInputs& in,
    const TowerSites& sites,
    const ZipLinkGraph& graph,
    const zipline::ZiplineSavedRoute& saved)
{
    const std::vector<zipline::ZiplineNode>& nodes = sites.nodes;

    std::vector<size_t> chain;
    chain.reserve(saved.towers.size());
    for (const zipline::ZiplineMark& tower : saved.towers) {
        size_t hit = kNoTower;
        double nearest = kZiplineTowerIdentityWu;
        for (size_t i = 0; i < nodes.size(); ++i) {
            if (!tower.level_id.empty() && nodes[i].level_id != tower.level_id) {
                continue;
            }
            const double distance = std::hypot(nodes[i].world_x - tower.x, nodes[i].world_y - tower.y, nodes[i].world_z - tower.z);
            if (distance <= nearest) {
                nearest = distance;
                hit = i;
            }
        }
        if (hit == kNoTower) {
            LogWarn << "ZiplineRoute: the edited path names a tower that is not in the powered records." << VAR(tower.level_id)
                    << VAR(tower.x) << VAR(tower.y) << VAR(tower.z);
            return std::nullopt;
        }
        chain.push_back(hit);
    }
    if (chain.size() < 2) {
        return std::nullopt;
    }

    // 已经在链上的某根塔时从那里接着走, 那里规划不出来再退回整条链
    const size_t entry = snapped_chain_entry(in, nodes, chain);
    if (entry + 1 >= chain.size()) {
        // 站在链尾时剩下的就是走路, 从链首重规划会把人又送回去
        LogWarn << "ZiplineRoute: we already stand on the last tower of the edited path, walking from here." << VAR(entry)
                << VAR(chain.size());
        return std::nullopt;
    }
    if (entry > 0) {
        if (std::optional<ZiplineRoute> route = plan_edited_chain(in, sites, graph, saved, chain, entry)) {
            return route;
        }
        LogWarn << "ZiplineRoute: cannot continue the edited path from where we stand, retrying from its first tower."
                << VAR(entry);
    }
    return plan_edited_chain(in, sites, graph, saved, chain, 0);
}

// 两段都指向 LegPicker 的缓存
struct PickedLegs
{
    Candidate candidate;
    const PlannedLeg* approach = nullptr;
    const PlannedLeg* departure = nullptr;
    double cost = 0.0;
};

// 两个缓存共用一份预算
struct LegPicker
{
    LegBudget budget;
    LegCache approach_cache { .side = LegSide::Approach };
    LegCache departure_cache { .side = LegSide::Departure };
    double best_cost = 0.0;
    std::optional<PickedLegs> best;
    bool truncated = false;
    bool interrupted = false;
};

void evaluate_candidates(LegPicker* picker, const PlanInputs& in, const TowerSites& sites, const std::vector<Candidate>& candidates)
{
    for (const auto& candidate : candidates) {
        if (in.request.maa_context != nullptr && MaaTaskerStopping(MaaContextGetTasker(in.request.maa_context))) {
            picker->interrupted = true;
            break;
        }
        if (candidate.lower_bound >= picker->best_cost) {
            break;
        }

        const PlannedLeg* approach = nullptr;
        const LegLookup approach_lookup =
            first_leg(&picker->approach_cache, &picker->budget, in, sites, sites.board_spots[candidate.mount], &approach);
        if (approach_lookup == LegLookup::OutOfBudget) {
            picker->truncated = true;
            break;
        }
        if (approach_lookup == LegLookup::Unplannable) {
            continue;
        }

        if (approach->length + candidate.zip_cost + sites.lb_to_goal[candidate.dismount] >= picker->best_cost) {
            continue;
        }

        const PlannedLeg* departure = nullptr;
        const LegLookup departure_lookup =
            first_leg(&picker->departure_cache, &picker->budget, in, sites, sites.land_spots[candidate.dismount], &departure);
        if (departure_lookup == LegLookup::OutOfBudget) {
            picker->truncated = true;
            break;
        }
        if (departure_lookup == LegLookup::Unplannable) {
            continue;
        }

        const double total = approach->length + candidate.zip_cost + departure->length;
        if (total >= picker->best_cost) {
            continue;
        }

        picker->best_cost = total;
        picker->best = PickedLegs { .candidate = candidate, .approach = approach, .departure = departure, .cost = total };
    }
}

// 先只比确定边候选, 都走不通才比不确定的, 混在一起比会让便宜的不确定直索赢
void pick_legs(LegPicker* picker, const PlanInputs& in, const TowerSites& sites, const std::vector<Candidate>& candidates)
{
    std::vector<Candidate> certain;
    std::vector<Candidate> uncertain;
    for (const Candidate& candidate : candidates) {
        if (candidate.certain) {
            certain.push_back(candidate);
        }
        else {
            uncertain.push_back(candidate);
        }
    }
    evaluate_candidates(picker, in, sites, certain);
    if (!picker->best && !picker->interrupted) {
        evaluate_candidates(picker, in, sites, uncertain);
    }
}

ZiplineRoute assemble_route(const PlanInputs& in, const TowerSites& sites, const ZipLinkGraph& graph, const PickedLegs& picked)
{
    ZiplineRoute route {
        .approach = picked.approach->path,
        .departure = picked.departure->path,
        .cost = picked.cost,
    };
    const std::vector<std::vector<size_t>>& links = picked.candidate.certain ? graph.certain : graph.all;
    std::vector<double> chain_cost;
    std::vector<size_t> chain_prev;
    solve_zip_chains(sites.nodes, links, graph.intercepted, in.cost, picked.candidate.mount, &chain_cost, &chain_prev);
    std::vector<size_t> chain;
    for (size_t at = picked.candidate.dismount; at != kNoTower; at = chain_prev[at]) {
        chain.push_back(at);
    }
    std::reverse(chain.begin(), chain.end());
    for (size_t hop = 0; hop < chain.size(); ++hop) {
        route.towers.push_back(sites.nodes[chain[hop]]);
        if (hop + 1 < chain.size()) {
            std::vector<zipline::ZiplineNode> alternates;
            for (const size_t other : links[chain[hop]]) {
                if (other != chain[hop + 1]) {
                    alternates.push_back(sites.nodes[other]);
                }
            }
            route.hop_alternates.push_back(std::move(alternates));
            std::vector<zipline::ZiplineNode> bystanders;
            for (const size_t other : graph.all[chain[hop]]) {
                if (other != chain[hop + 1] && !linked(links, chain[hop], other)) {
                    bystanders.push_back(sites.nodes[other]);
                }
            }
            const std::vector<InterceptedHop>& intercepted = graph.intercepted[chain[hop]];
            const auto stop = std::ranges::find(intercepted, chain[hop + 1], &InterceptedHop::to);
            if (stop != intercepted.end() && !linked(graph.all, chain[hop], stop->interceptor)) {
                bystanders.push_back(sites.nodes[stop->interceptor]);
            }
            route.hop_bystanders.push_back(std::move(bystanders));
        }
    }
    if (in.request.capture_diagnostics) {
        route.diagnostics.push_back(picked.approach->diagnostic);
        route.diagnostics.push_back(picked.departure->diagnostic);
    }
    const navmesh::WorldPoint& approach_from =
        route.approach.points.size() >= 2 ? route.approach.points[route.approach.points.size() - 2] : in.request.start;
    route.mount_spots = mount_spots(
        in.param,
        in.request.locator_zone,
        in.frame,
        route.towers.front(),
        in.frames.footprint(route.towers.front().template_id),
        approach_from,
        in.request.start,
        sites.supply_points);
    // 全被排除时退回上索步行的终点, 那一点规划时已避开禁区
    std::erase_if(route.mount_spots, [&](const navmesh::WorldPoint& spot) { return inside_no_go(in.request, spot); });
    return route;
}

// outcome 是这条腿记进哪本账, nullptr 表示不记账
std::optional<ZiplineRoute> no_zipline(
    ZiplineOutcome* outcomes,
    const ZiplineLegRequest& request,
    bool walking_baseline_available,
    const char* why,
    bool ZiplineOutcome::* outcome)
{
    if (walking_baseline_available) {
        LogInfo << "ZiplineRoute: walking this leg instead." << VAR(why) << VAR_AS(navmesh_zone, request.navmesh_zone);
    }
    else {
        LogInfo << "ZiplineRoute: no bridge for the disconnected walking leg." << VAR(why) << VAR_AS(navmesh_zone, request.navmesh_zone);
    }
    if (outcome) {
        outcomes->*outcome = true;
    }
    return std::nullopt;
}

} // namespace

ZiplineNodeRef ToNodeRef(const zipline::ZiplineNode& node)
{
    ZiplineNodeRef ref;
    ref.level_id = node.level_id;
    ref.world_x = node.world_x;
    ref.world_y = node.world_y;
    ref.world_z = node.world_z;
    ref.has_world = true;
    ref.x = node.x;
    ref.y = node.y;
    ref.height = node.height;
    return ref;
}

ZiplineOutcome* ThreadZiplineOutcome()
{
    return &g_outcome;
}

std::optional<ZiplineRoute> PlanZiplineRoute(ZiplineOutcome* outcome, const NaviParam& param, const ZiplineLegRequest& request)
{
    if (!param.zipline_enabled) {
        return std::nullopt;
    }

    const bool walking_baseline_available = request.baseline_cost.has_value();

    const std::shared_ptr<const ZiplineData> data = shared_data();
    if (!data->ok || data->frames.empty()) {
        return no_zipline(outcome, request, walking_baseline_available, "no zipline calibration on disk", &ZiplineOutcome::no_data);
    }

    const zipline::ZiplineFrame* frame = data->frames.findByZone(request.navmesh_zone);
    if (!frame) {
        return no_zipline(outcome, request, walking_baseline_available, "this zone is not calibrated", nullptr);
    }

    // 每段路都会来问一次, 短路先挡掉, 缺账号和缺坐标只在值得坐滑索的路上才算数
    const zipline::ZiplineCostModel& cost = data->frames.cost();
    const double baseline_length = request.baseline_cost.value_or(0.0);
    const double gain_threshold = walking_baseline_available ? baseline_length - cost.min_gain : std::numeric_limits<double>::infinity();
    // 手工路径按 (区, 终点) 命中; 起点由本次实际位置决定, 不参与匹配
    // path 的终点可以因为自定义拍照点而改变, 匹配仍回到原观察点保存的那条链.
    const double match_goal_x = param.zipline_match_goal ? (*param.zipline_match_goal)[0] : request.goal.x;
    const double match_goal_y = param.zipline_match_goal ? (*param.zipline_match_goal)[1] : request.goal.y;
    const std::optional<double> match_deck_y = param.zipline_match_deck_y ? param.zipline_match_deck_y : request.goal_deck_y;
    const zipline::ZiplineSavedRoute* saved_route =
        data->routes.find(param.zipline_account_id, request.navmesh_zone, match_goal_x, match_goal_y, match_deck_y);
    if (saved_route != nullptr) {
        LogInfo << "ZiplineRoute: an edited path matches this leg." << VAR(request.navmesh_zone) << VAR(request.goal.x)
                << VAR(request.goal.y) << VAR(match_goal_x) << VAR(match_goal_y) << VAR(saved_route->label)
                << VAR(saved_route->towers.size());
    }
    else if (request.saved_route_only) {
        // 只认保存的路径, 这里不必再搜: 搜出来的自动方案没跟步行比过成本, 不能直接顶替作者路线
        return std::nullopt;
    }

    // 手工路径是用户的明确选择, 不再按步行成本否决, 只在走不通时回退
    if (walking_baseline_available && saved_route == nullptr && gain_threshold <= cost.mount_penalty) {
        return no_zipline(
            outcome,
            request,
            walking_baseline_available,
            "the walk is too short for any zipline to pay off",
            &ZiplineOutcome::not_chosen);
    }

    if (param.zipline_account_id.empty()) {
        outcome->account_unknown = true;
        return std::nullopt;
    }

    TowerSites sites = collect_powered_towers(param, *data, *frame);
    if (sites.outdated) {
        outcome->outdated_data = true;
    }
    if (sites.nodes.size() < 2) {
        return no_zipline(
            outcome,
            request,
            walking_baseline_available,
            "no powered ziplines recorded in this zone",
            &ZiplineOutcome::no_data);
    }

    const PlanInputs in {
        .param = param,
        .request = request,
        .frames = data->frames,
        .frame = *frame,
        .cost = cost,
        .gain_threshold = gain_threshold,
    };
    find_boarding_spots(&sites, in);
    if (sites.spots.empty()) {
        return no_zipline(
            outcome,
            request,
            walking_baseline_available,
            "not one zipline here can be walked up to",
            &ZiplineOutcome::not_chosen);
    }

    split_by_region(&sites, in);
    drop_unboardable(&sites, param);
    if (request.start_tower) {
        board_only_at(&sites, *request.start_tower, request.start);
    }
    if (none_usable(sites.board_spots) || none_usable(sites.land_spots)) {
        return no_zipline(
            outcome,
            request,
            walking_baseline_available,
            "no zipline can be boarded from here, or none of them lands near the destination",
            &ZiplineOutcome::not_chosen);
    }

    walk_bounds(&sites, in);
    ZipLinkGraph graph = build_rope_graph(in, sites);
    const std::vector<std::vector<size_t>> certain_before_bans = graph.certain;
    ban_failed_hops(&graph, param, sites.nodes);
    drop_intercepted_from_certain(&graph, certain_before_bans);

    if (saved_route != nullptr) {
        if (std::optional<ZiplineRoute> edited = plan_edited_path(in, sites, graph, *saved_route)) {
            g_outcome.used = true;
            return edited;
        }
        if (request.saved_route_only) {
            LogWarn << "ZiplineRoute: the edited path does not fit this leg, expanding the walk instead."
                    << VAR(request.navmesh_zone) << VAR(request.goal.x) << VAR(request.goal.y);
            return std::nullopt;
        }
        LogWarn << "ZiplineRoute: the edited path does not fit this leg, searching instead." << VAR(request.navmesh_zone)
                << VAR(request.goal.x) << VAR(request.goal.y);
    }

    const std::vector<Candidate> candidates = collect_candidates(in, sites, graph);
    if (candidates.empty()) {
        return no_zipline(
            outcome,
            request,
            walking_baseline_available,
            "no reachable pair of ziplines leads anywhere useful",
            &ZiplineOutcome::not_chosen);
    }

    LegPicker picker;
    picker.best_cost = in.gain_threshold;
    pick_legs(&picker, in, sites, candidates);
    if (picker.truncated) {
        LogWarn << "ZiplineRoute: plan budget exhausted, decided on the candidates evaluated so far" << VAR(kMaxExtraPlans)
                << VAR(candidates.size());
    }
    if (!picker.best) {
        return no_zipline(
            outcome,
            request,
            walking_baseline_available,
            walking_baseline_available ? "no zipline route beats walking" : "no feasible zipline bridge to target",
            picker.truncated || picker.interrupted ? nullptr : &ZiplineOutcome::not_chosen);
    }

    std::optional<ZiplineRoute> best = assemble_route(in, sites, graph, *picker.best);
    LogInfo << "ZiplineRoute: picked" << VAR(walking_baseline_available) << VAR(baseline_length) << VAR(best->cost)
            << VAR(best->towers.size()) << VAR(best->towers.front().x) << VAR(best->towers.front().y) << VAR(best->towers.back().x)
            << VAR(best->towers.back().y);
    outcome->used = true;
    return best;
}

} // namespace mapnavigator
