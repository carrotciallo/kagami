// SPDX-License-Identifier: Apache-2.0
// Agents that walk along paths (docs/gameplay.md §9.1).
#include "navigate.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace kagami::runtime {
namespace {

/// Between two paths of an agent; up to kSpread more, so that agents that started together ask in
/// different ticks.
constexpr std::uint32_t kReplanTicks = 15;
constexpr std::uint32_t kSpread = 4;
/// A goal that moved less waits for the next path, m.
constexpr double kGoalDrift = 0.5;
/// A corner this near is reached, m; the last one when it is as near as the agent shall stop.
constexpr double kCornerReach = 0.1;
constexpr double kMinEndReach = 0.01;

[[nodiscard]] double across(const Vec3d& a, const Vec3d& b) noexcept {
    const Vec3d way = b - a;
    return std::sqrt((way.x * way.x) + (way.z * way.z));
}

[[nodiscard]] bool drifted(const Vec3d& a, const Vec3d& b) noexcept {
    const Vec3d way = b - a;
    return (way.x * way.x) + (way.y * way.y) + (way.z * way.z) > kGoalDrift * kGoalDrift;
}

[[nodiscard]] bool atCorner(const NavAgent& agent, const Vec3d& at) noexcept {
    const double reach = agent.last == 0 ? kCornerReach
                                         : std::clamp(static_cast<double>(agent.stopDistance),
                                                      kMinEndReach, kCornerReach);
    return across(at, agent.corner) <= reach;
}

/// Finds the way from `at` and picks the corner to walk to.
void plan(NavAgent& agent, const Vec3d& at, const std::optional<navigation::Path>& path) {
    agent.planned = agent.goal;
    if (!path) {
        agent.status = NavStatus::Blocked;
        agent.corner = at;
        agent.last = 1;
        return;
    }
    agent.status = path->reached ? NavStatus::Moving : NavStatus::Blocked;
    const auto next = std::ranges::find_if(
        path->points, [&at](const Vec3d& point) { return across(at, point) > kCornerReach; });
    agent.corner = next != path->points.end() ? *next : path->points.back();
    agent.last = next == path->points.end() || next + 1 == path->points.end() ? 1 : 0;
}

/// Whether the agent walks on. `height` is that of agents: a goal on another floor is not reached.
[[nodiscard]] bool advance(NavAgent& agent, Entity entity, const Vec3d& at, double height,
                           const Registry& registry, const EntityPhysics& physics,
                           Navigator& navigator) {
    if (across(at, agent.goal) <= agent.stopDistance && std::abs(at.y - agent.goal.y) <= height) {
        agent.status = NavStatus::Arrived;
        agent.planned = agent.goal;
        agent.corner = at;
        agent.last = 1;
        agent.replan = 0;
        return false;
    }
    const bool there = atCorner(agent, at);
    const bool moved = drifted(agent.goal, agent.planned);
    if (agent.status == NavStatus::Arrived && there && !moved && agent.replan != 0) {
        --agent.replan;
        return false; // The goal is off the mesh, and this is the nearest place.
    }
    const bool walking = agent.status == NavStatus::Moving || agent.status == NavStatus::Blocked;
    // At the end of a path, a goal that moved only a little since has not been reached yet.
    const bool onwards =
        there &&
        (agent.last == 0 || (agent.status == NavStatus::Moving && agent.goal != agent.planned));
    if (!walking || moved || agent.replan == 0 || onwards) {
        plan(agent, at, navigator.findPath(registry, physics, at, agent.goal));
        agent.replan = kReplanTicks + (entity.index() % kSpread);
    } else {
        --agent.replan;
    }
    if (agent.last == 0 || !atCorner(agent, at)) {
        return true;
    }
    if (agent.status == NavStatus::Moving) {
        agent.status = NavStatus::Arrived;
    }
    return false;
}

} // namespace

void moveAgent(NavAgent& agent, const Vec3d& offset) noexcept {
    agent.goal = agent.goal + offset;
    agent.corner = agent.corner + offset;
    agent.planned = agent.planned + offset;
    agent.replan = 0;
}

void stepAgents(Registry& registry, const EntityPhysics& physics, Navigator& navigator,
                float seconds) {
    std::vector<Entity> agents; // Adding a component moves the others.
    registry.each<const NavAgent, const Character, const Transform>(
        [&agents](Entity entity, const NavAgent& agent, const Character&, const Transform&) {
            if (agent.active != 0 || agent.status != NavStatus::Idle) {
                agents.push_back(entity);
            }
        });
    const double height = registry.resource<Navigation>().agentHeight;
    for (const Entity entity : agents) {
        const auto* present = registry.get<CharacterInput>(entity);
        CharacterInput input = present != nullptr ? *present : CharacterInput{};
        NavAgent& agent = *registry.get<NavAgent>(entity);
        const Vec3d at = registry.get<Transform>(entity)->position;
        input.velocity = {};
        input.facing = {};
        if (agent.active == 0) {
            agent.status = NavStatus::Idle; // Stops once.
        } else if (advance(agent, entity, at, height, registry, physics, navigator)) {
            const double distance = std::max(across(at, agent.corner), 1e-6);
            const Vec3 direction{static_cast<float>((agent.corner.x - at.x) / distance), 0.0F,
                                 static_cast<float>((agent.corner.z - at.z) / distance)};
            // Not past the corner.
            input.velocity =
                direction * std::min(agent.speed, static_cast<float>(distance) / seconds);
            input.facing = direction;
        }
        registry.set(entity, input);
    }
}

} // namespace kagami::runtime
