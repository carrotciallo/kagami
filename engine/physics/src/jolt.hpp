// SPDX-License-Identifier: Apache-2.0
#pragma once

// Private Jolt include set for engine/physics. Jolt/Jolt.h must come first.

// clang-format off
#include <Jolt/Jolt.h>
// clang-format on

// Build-flag guards (cmake/KagamiDependencies.cmake): MSVC x64 builds Jolt for AVX2 like the
// other compilers, and sanitizer builds disable Jolt's allocators so ASan sees every block.
#if defined(_MSC_VER) && !defined(__clang__) && defined(_M_X64) &&                                 \
    (!defined(__AVX2__) || !defined(JPH_USE_AVX2))
#error "MSVC x64 must build Jolt with /arch:AVX2 and JPH_USE_AVX2"
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) // GCC
#define KAGAMI_JOLT_SANITIZED
#endif
#ifdef __has_feature // Clang
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define KAGAMI_JOLT_SANITIZED
#endif
#endif
#if defined(KAGAMI_JOLT_SANITIZED) &&                                                              \
    (!defined(JPH_DISABLE_TEMP_ALLOCATOR) || !defined(JPH_DISABLE_CUSTOM_ALLOCATOR))
#error "sanitizer builds must define JPH_DISABLE_TEMP_ALLOCATOR and JPH_DISABLE_CUSTOM_ALLOCATOR"
#endif

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/StreamWrapper.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Character/CharacterVirtual.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayerInterfaceTable.h>
#include <Jolt/Physics/Collision/BroadPhase/ObjectVsBroadPhaseLayerFilterTable.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/ObjectLayerPairFilterTable.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/StateRecorderImpl.h>
#include <Jolt/RegisterTypes.h>

/// Object layers: static geometry never collides with itself.
namespace kagami::physics::layers {
inline constexpr JPH::ObjectLayer kNonMoving = 0;
inline constexpr JPH::ObjectLayer kMoving = 1;
inline constexpr JPH::uint kCount = 2;
} // namespace kagami::physics::layers
