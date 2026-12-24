# SPDX-License-Identifier: Apache-2.0
# Patch step of Jolt Physics (KagamiDependencies.cmake), run in its source directory. The step of a
# character must not depend on the broad-phase tree, which a rollback does not reproduce
# (docs/physics.md §6.2).

include("${CMAKE_CURRENT_LIST_DIR}/KagamiPatch.cmake")

# A sweep kept the first of several hits at one fraction, in the order of the tree. That is common:
# every body that overlaps the start is hit at 0. Now the lowest body wins, and bodies are visited as
# long as a cast, which ends within its tolerance, may still tie.
kagami_patch(Jolt/Physics/Character/CharacterVirtual.cpp
    "if (inResult.mFraction < mContact.mFraction // Since"
    "if (inResult.mFraction <= mContact.mFraction // Since")
kagami_patch(Jolt/Physics/Character/CharacterVirtual.cpp
    "if (contact.mDistance + contact.mContactNormal.Dot(mDisplacement) < -mCharacter->mCollisionTolerance\n"
    "if ((contact.mFraction < mContact.mFraction || ContactOrderingPredicate()(contact, mContact))\n\t\t\t&& contact.mDistance + contact.mContactNormal.Dot(mDisplacement) < -mCharacter->mCollisionTolerance\n")
kagami_patch(Jolt/Physics/Character/CharacterVirtual.cpp
    "\t\t\tUpdateEarlyOutFraction(contact.mFraction);"
    "\t\t\tUpdateEarlyOutFraction(min(GetEarlyOutFraction(), contact.mFraction + cDefaultCollisionTolerance / mDisplacement.Length()));")
