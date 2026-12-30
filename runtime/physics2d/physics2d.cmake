# Physics2D (runtime/physics2d): Unity's 2D physics over Box2D. Included from the root CMakeLists.txt after
# radical_runtime is defined, for every host (PC and the Vita).

include(FetchContent)
# Box2D v2.4.2 (MIT), the engine Unity's classic Physics2D is built on. Its release tag, pinned by commit, not
# vendored; fetched with git as the other libraries are (runtime/render/render.cmake). Only its sources are built:
# its own CMake project isn't configured.
radical_fetch_declare(box2d
  GIT_REPOSITORY https://github.com/erincatto/box2d.git
  GIT_TAG 411acc32eb6d4f2e96fc70ddbdf01fe5f9b16230  # v2.4.2
  SOURCE_SUBDIR no-cmake  # no such folder: nothing of the repository's own build is configured
)
FetchContent_MakeAvailable(box2d)
set(RADICAL_BOX2D_SOURCES)
foreach(f
    collision/b2_chain_shape collision/b2_circle_shape collision/b2_collide_circle
    collision/b2_collide_edge collision/b2_collide_polygon collision/b2_collision collision/b2_distance
    collision/b2_edge_shape collision/b2_polygon_shape collision/b2_time_of_impact
    common/b2_block_allocator common/b2_draw common/b2_math common/b2_settings common/b2_stack_allocator
    common/b2_timer
    dynamics/b2_body dynamics/b2_chain_circle_contact dynamics/b2_chain_polygon_contact dynamics/b2_circle_contact
    dynamics/b2_contact dynamics/b2_contact_manager dynamics/b2_contact_solver dynamics/b2_distance_joint
    dynamics/b2_edge_circle_contact dynamics/b2_edge_polygon_contact dynamics/b2_friction_joint
    dynamics/b2_gear_joint dynamics/b2_island dynamics/b2_joint dynamics/b2_motor_joint dynamics/b2_mouse_joint
    dynamics/b2_polygon_circle_contact dynamics/b2_polygon_contact dynamics/b2_prismatic_joint
    dynamics/b2_pulley_joint dynamics/b2_revolute_joint dynamics/b2_weld_joint dynamics/b2_wheel_joint
    dynamics/b2_world_callbacks
    rope/b2_rope)
  list(APPEND RADICAL_BOX2D_SOURCES ${box2d_SOURCE_DIR}/src/${f}.cpp)
endforeach()
# Box2D files Radical changes: copies made at configure time under radical-box2d/ (the fetched sources stay as they
# are), each change an exact replacement of text that must appear once; the build fails if Box2D's code no longer
# matches. All of Box2D's public headers are copied there (its headers include each other by file name, so one
# changed header among unchanged ones would leave both versions reachable), and only that copy is on the include path.
set(RADICAL_B2_COPY ${CMAKE_CURRENT_BINARY_DIR}/radical-box2d)
function(radical_box2d_read var rel)
  file(READ ${box2d_SOURCE_DIR}/${rel} text)
  set(${var} "${text}" PARENT_SCOPE)
endfunction()
function(radical_box2d_replace var rel from to)
  string(FIND "${${var}}" "${from}" at)
  string(FIND "${${var}}" "${from}" last REVERSE)
  if(at EQUAL -1 OR NOT at EQUAL last)
    message(FATAL_ERROR "Box2D's ${rel} changed (\"${from}\" not found once): update runtime/physics2d/physics2d.cmake")
  endif()
  string(REPLACE "${from}" "${to}" text "${${var}}")
  set(${var} "${text}" PARENT_SCOPE)
endfunction()
function(radical_box2d_write rel text)
  set(old "")
  if(EXISTS ${RADICAL_B2_COPY}/${rel})
    file(READ ${RADICAL_B2_COPY}/${rel} old)
  endif()
  if(NOT old STREQUAL text)
    file(WRITE ${RADICAL_B2_COPY}/${rel} "${text}")
  endif()
endfunction()

set(RADICAL_B2_EDITED_HEADERS include/box2d/b2_body.h include/box2d/b2_broad_phase.h include/box2d/b2_distance_joint.h
  include/box2d/b2_dynamic_tree.h include/box2d/b2_fixture.h include/box2d/b2_math.h include/box2d/b2_mouse_joint.h
  include/box2d/b2_revolute_joint.h include/box2d/b2_world.h)
file(GLOB RADICAL_B2_HEADERS RELATIVE ${box2d_SOURCE_DIR} ${box2d_SOURCE_DIR}/include/box2d/*.h)
list(REMOVE_ITEM RADICAL_B2_HEADERS ${RADICAL_B2_EDITED_HEADERS})
foreach(h ${RADICAL_B2_HEADERS})
  radical_box2d_read(text ${h})
  radical_box2d_write(${h} "${text}")
endforeach()

# A body's rotation (b2Rot from its angle, every step) and its angle back (b2Rot::GetAngle) use Radical's float sin,
# cos and atan2 (core/det_math.h), not the C library's sinf, cosf and atan2f: those differ in the last bit between
# MinGW, glibc and the Vita's newlib, and a rotation a bit off moved a whole fight (a boss died 1,700 frames apart on
# Windows and Linux).
radical_box2d_read(RADICAL_B2_MATH_H include/box2d/b2_math.h)
radical_box2d_replace(RADICAL_B2_MATH_H include/box2d/b2_math.h
  "#include \"b2_settings.h\"\n"
  "#include \"b2_settings.h\"\n\n// Radical: platform-independent float trigonometry (runtime/core/det_math.h).\nnamespace radical { namespace detmath {\nvoid sincos(float x, float& s, float& c);\nfloat atan2(float y, float x);\n} }\n")
radical_box2d_replace(RADICAL_B2_MATH_H include/box2d/b2_math.h
  "#define\tb2Atan2(y, x)\tatan2f(y, x)"
  "#define\tb2Atan2(y, x)\tradical::detmath::atan2(y, x)")
foreach(fn "explicit b2Rot(float angle)" "void Set(float angle)")
  radical_box2d_replace(RADICAL_B2_MATH_H include/box2d/b2_math.h
    "${fn}\n\t{\n\t\t/// TODO_ERIN optimize\n\t\ts = sinf(angle);\n\t\tc = cosf(angle);"
    "${fn}\n\t{\n\t\tradical::detmath::sincos(angle, s, c);")
endforeach()
radical_box2d_write(include/box2d/b2_math.h "${RADICAL_B2_MATH_H}")

# Unity's CollisionDetectionMode2D: a contact gets a time-of-impact pass only when one of its two bodies is Continuous
# (a Box2D bullet), whatever the bodies' types. Box2D also runs it for every dynamic body against static and kinematic
# ones, so a Discrete body stopped at a wall a step before Unity's contact. b2World::SolveTOI's pair test is changed.
radical_box2d_read(RADICAL_B2_WORLD src/dynamics/b2_world.cpp)
foreach(side A B)
  # Radical: Unity's rule, time of impact only for a pair with a Continuous (bullet) body.
  radical_box2d_replace(RADICAL_B2_WORLD src/dynamics/b2_world.cpp
    "bool collide${side} = b${side}->IsBullet() || type${side} != b2_dynamicBody;"
    "bool collide${side} = b${side}->IsBullet();")
endforeach()

# b2DistanceJoint, as Unity's SpringJoint2D (Box2D 2.3's soft distance joint) has it:
# - SetSpringFrequency: a spring given by frequency and damping ratio. Each step's InitVelocityConstraints turns them
#   into stiffness and damping from that step's effective mass along the joint (both bodies' masses and inertias at the
#   anchors' leverage), as Box2D 2.3 did; v2.4's b2LinearStiffness converts once, from the masses alone.
# - SetLocalAnchors: the anchors move in place (a Transform's scale or mirroring changed, a script set an anchor),
#   keeping the joint's accumulated impulses, as its length already can.
radical_box2d_read(RADICAL_B2_DISTANCE_JOINT_H include/box2d/b2_distance_joint.h)
radical_box2d_replace(RADICAL_B2_DISTANCE_JOINT_H include/box2d/b2_distance_joint.h
  "\tfloat SetLength(float length);"
  "\tfloat SetLength(float length);\n\n\t/// Radical: set both local anchors (relative to each body's origin).\n\tvoid SetLocalAnchors(const b2Vec2& anchorA, const b2Vec2& anchorB) { m_localAnchorA = anchorA; m_localAnchorB = anchorB; }\n\n\t/// Radical: a spring at this frequency (Hz) and damping ratio, its stiffness and damping taken from each step's\n\t/// effective mass (Box2D 2.3's soft distance joint). 0 Hz: stiffness and damping as set.\n\tvoid SetSpringFrequency(float frequencyHz, float dampingRatio) { m_frequencyHz = frequencyHz; m_dampingRatio = dampingRatio; }")
radical_box2d_replace(RADICAL_B2_DISTANCE_JOINT_H include/box2d/b2_distance_joint.h
  "\tb2Vec2 m_localAnchorA;"
  "\tfloat m_frequencyHz = 0.0f;\n\tfloat m_dampingRatio = 0.0f;\n\tb2Vec2 m_localAnchorA;")
radical_box2d_write(include/box2d/b2_distance_joint.h "${RADICAL_B2_DISTANCE_JOINT_H}")
radical_box2d_read(RADICAL_B2_DISTANCE_JOINT_CPP src/dynamics/b2_distance_joint.cpp)
radical_box2d_replace(RADICAL_B2_DISTANCE_JOINT_CPP src/dynamics/b2_distance_joint.cpp
  "\tm_mass = invMass != 0.0f ? 1.0f / invMass : 0.0f;"
  "\tm_mass = invMass != 0.0f ? 1.0f / invMass : 0.0f;\n\n\t// Radical: Box2D 2.3's spring, from this step's effective mass.\n\tif (m_frequencyHz > 0.0f)\n\t{\n\t\tfloat omega = 2.0f * b2_pi * m_frequencyHz;\n\t\tm_stiffness = m_mass * omega * omega;\n\t\tm_damping = 2.0f * m_mass * m_dampingRatio * omega;\n\t}")
radical_box2d_write(src/dynamics/b2_distance_joint.cpp "${RADICAL_B2_DISTANCE_JOINT_CPP}")
list(REMOVE_ITEM RADICAL_BOX2D_SOURCES ${box2d_SOURCE_DIR}/src/dynamics/b2_distance_joint.cpp)
list(APPEND RADICAL_BOX2D_SOURCES ${RADICAL_B2_COPY}/src/dynamics/b2_distance_joint.cpp)

# b2RevoluteJoint, as Unity's HingeJoint2D has it:
# - SetLocalAnchors: update anchors in place (Transform scale or script anchor writes) without recreating the joint.
# - SetUseConnectedAnchor: Unity 6's HingeJoint2D.useConnectedAnchor disables the point-to-point positional constraint
#   while keeping motor and angle limits active.
radical_box2d_read(RADICAL_B2_REVOLUTE_JOINT_H include/box2d/b2_revolute_joint.h)
radical_box2d_replace(RADICAL_B2_REVOLUTE_JOINT_H include/box2d/b2_revolute_joint.h
  "\tconst b2Vec2& GetLocalAnchorB() const  { return m_localAnchorB; }"
  "\tconst b2Vec2& GetLocalAnchorB() const  { return m_localAnchorB; }\n\n\t/// Radical: set both local anchors (relative to each body's origin).\n\tvoid SetLocalAnchors(const b2Vec2& anchorA, const b2Vec2& anchorB) { m_localAnchorA = anchorA; m_localAnchorB = anchorB; }\n\n\t/// Radical: enable/disable the point-to-point positional constraint (Unity 6 HingeJoint2D.useConnectedAnchor).\n\tvoid SetUseConnectedAnchor(bool flag);\n\tbool GetUseConnectedAnchor() const { return m_useConnectedAnchor; }")
radical_box2d_replace(RADICAL_B2_REVOLUTE_JOINT_H include/box2d/b2_revolute_joint.h
  "\tbool m_enableLimit;"
  "\tbool m_enableLimit;\n\tbool m_useConnectedAnchor;")
radical_box2d_write(include/box2d/b2_revolute_joint.h "${RADICAL_B2_REVOLUTE_JOINT_H}")
radical_box2d_read(RADICAL_B2_REVOLUTE_JOINT_CPP src/dynamics/b2_revolute_joint.cpp)
radical_box2d_replace(RADICAL_B2_REVOLUTE_JOINT_CPP src/dynamics/b2_revolute_joint.cpp
  "\tm_enableMotor = def->enableMotor;"
  "\tm_enableMotor = def->enableMotor;\n\tm_useConnectedAnchor = true;")
radical_box2d_replace(RADICAL_B2_REVOLUTE_JOINT_CPP src/dynamics/b2_revolute_joint.cpp
  "void b2RevoluteJoint::EnableLimit(bool flag)"
  "void b2RevoluteJoint::SetUseConnectedAnchor(bool flag)\n{\n\tif (flag != m_useConnectedAnchor)\n\t{\n\t\tm_bodyA->SetAwake(true);\n\t\tm_bodyB->SetAwake(true);\n\t\tm_useConnectedAnchor = flag;\n\t\tif (!flag) m_impulse.SetZero();\n\t}\n}\n\nvoid b2RevoluteJoint::EnableLimit(bool flag)")
radical_box2d_replace(RADICAL_B2_REVOLUTE_JOINT_CPP src/dynamics/b2_revolute_joint.cpp
  "\tif (m_enableMotor == false || fixedRotation)\n\t{\n\t\tm_motorImpulse = 0.0f;\n\t}"
  "\tif (m_enableMotor == false || fixedRotation)\n\t{\n\t\tm_motorImpulse = 0.0f;\n\t}\n\n\tif (m_useConnectedAnchor == false)\n\t{\n\t\tm_impulse.SetZero();\n\t}")
radical_box2d_replace(RADICAL_B2_REVOLUTE_JOINT_CPP src/dynamics/b2_revolute_joint.cpp
  "\t// Solve point-to-point constraint\n\t{\n\t\tb2Vec2 Cdot = vB + b2Cross(wB, m_rB) - vA - b2Cross(wA, m_rA);"
  "\t// Solve point-to-point constraint\n\tif (m_useConnectedAnchor)\n\t{\n\t\tb2Vec2 Cdot = vB + b2Cross(wB, m_rB) - vA - b2Cross(wA, m_rA);")
radical_box2d_replace(RADICAL_B2_REVOLUTE_JOINT_CPP src/dynamics/b2_revolute_joint.cpp
  "\t// Solve point-to-point constraint.\n\t{\n\t\tqA.Set(aA);"
  "\t// Solve point-to-point constraint.\n\tif (m_useConnectedAnchor)\n\t{\n\t\tqA.Set(aA);")
radical_box2d_write(src/dynamics/b2_revolute_joint.cpp "${RADICAL_B2_REVOLUTE_JOINT_CPP}")
list(REMOVE_ITEM RADICAL_BOX2D_SOURCES ${box2d_SOURCE_DIR}/src/dynamics/b2_revolute_joint.cpp)
list(APPEND RADICAL_BOX2D_SOURCES ${RADICAL_B2_COPY}/src/dynamics/b2_revolute_joint.cpp)

# b2MouseJoint, as Unity's TargetJoint2D has it:
# - SetLocalAnchorB: allow an explicit body-local anchor instead of assuming the anchor starts on the target.
# - SetSpringFrequency: Box2D 2.3's frequency/dampingRatio spring recomputed from bodyB's mass each step, with
#   Unity's frequency <= 0 rigid limit (exact k -> inf limit: gamma = 0, beta = inv_dt) and overflow guards.
radical_box2d_read(RADICAL_B2_MOUSE_JOINT_H include/box2d/b2_mouse_joint.h)
radical_box2d_replace(RADICAL_B2_MOUSE_JOINT_H include/box2d/b2_mouse_joint.h
  "\tconst b2Vec2& GetTarget() const;"
  "\tconst b2Vec2& GetTarget() const;\n\n\t/// Radical: set the local anchor on bodyB (relative to bodyB's origin).\n\tvoid SetLocalAnchorB(const b2Vec2& anchorB) { m_localAnchorB = anchorB; }\n\tconst b2Vec2& GetLocalAnchorB() const { return m_localAnchorB; }\n\n\t/// Radical: spring at frequency (Hz) and damping ratio from bodyB's mass each step (Box2D 2.3).\n\t/// frequencyHz <= 0 selects Unity's rigid mode (k -> inf limit, subject to maxForce).\n\tvoid SetSpringFrequency(float frequencyHz, float dampingRatio) { m_useFrequency = true; m_frequencyHz = frequencyHz; m_dampingRatio = dampingRatio; }")
radical_box2d_replace(RADICAL_B2_MOUSE_JOINT_H include/box2d/b2_mouse_joint.h
  "\tb2Vec2 m_localAnchorB;"
  "\tbool m_useFrequency = false;\n\tfloat m_frequencyHz = 0.0f;\n\tfloat m_dampingRatio = 0.0f;\n\tb2Vec2 m_localAnchorB;")
radical_box2d_write(include/box2d/b2_mouse_joint.h "${RADICAL_B2_MOUSE_JOINT_H}")
radical_box2d_read(RADICAL_B2_MOUSE_JOINT_CPP src/dynamics/b2_mouse_joint.cpp)
radical_box2d_replace(RADICAL_B2_MOUSE_JOINT_CPP src/dynamics/b2_mouse_joint.cpp
  "#include \"box2d/b2_time_step.h\""
  "#include \"box2d/b2_time_step.h\"\n#include <cmath>")
radical_box2d_replace(RADICAL_B2_MOUSE_JOINT_CPP src/dynamics/b2_mouse_joint.cpp
  "\tfloat d = m_damping;\n\tfloat k = m_stiffness;\n\n\t// magic formulas\n\t// gamma has units of inverse mass.\n\t// beta has units of inverse time.\n\tfloat h = data.step.dt;\n\tm_gamma = h * (d + h * k);\n\tif (m_gamma != 0.0f)\n\t{\n\t\tm_gamma = 1.0f / m_gamma;\n\t}\n\tm_beta = h * k * m_gamma;"
  "\t// magic formulas\n\t// gamma has units of inverse mass.\n\t// beta has units of inverse time.\n\tfloat h = data.step.dt;\n\tif (m_useFrequency)\n\t{\n\t\tbool soft = false;\n\t\tif (m_frequencyHz > 0.0f && std::isfinite(m_frequencyHz) && std::isfinite(m_dampingRatio))\n\t\t{\n\t\t\tfloat mass = m_bodyB->GetMass();\n\t\t\tfloat omega = 2.0f * b2_pi * m_frequencyHz;\n\t\t\tfloat d = 2.0f * mass * m_dampingRatio * omega;\n\t\t\tfloat k = mass * omega * omega;\n\t\t\tfloat denom = h * (d + h * k);\n\t\t\tif (std::isfinite(denom) && denom > 0.0f && std::isfinite(k))\n\t\t\t{\n\t\t\t\tfloat gamma = 1.0f / denom;\n\t\t\t\tfloat beta = h * k * gamma;\n\t\t\t\tif (std::isfinite(gamma) && std::isfinite(beta))\n\t\t\t\t{\n\t\t\t\t\tm_gamma = gamma;\n\t\t\t\t\tm_beta = beta;\n\t\t\t\t\tsoft = true;\n\t\t\t\t}\n\t\t\t}\n\t\t}\n\t\tif (!soft)\n\t\t{\n\t\t\t// Exact k -> inf rigid limit (Unity frequency <= 0, or stiffness/denom overflow).\n\t\t\tm_gamma = 0.0f;\n\t\t\tm_beta = (m_bodyB->GetMass() > 0.0f) ? data.step.inv_dt : 0.0f;\n\t\t}\n\t}\n\telse\n\t{\n\t\tfloat d = m_damping;\n\t\tfloat k = m_stiffness;\n\t\tm_gamma = h * (d + h * k);\n\t\tif (m_gamma != 0.0f)\n\t\t{\n\t\t\tm_gamma = 1.0f / m_gamma;\n\t\t}\n\t\tm_beta = h * k * m_gamma;\n\t}")
radical_box2d_write(src/dynamics/b2_mouse_joint.cpp "${RADICAL_B2_MOUSE_JOINT_CPP}")
list(REMOVE_ITEM RADICAL_BOX2D_SOURCES ${box2d_SOURCE_DIR}/src/dynamics/b2_mouse_joint.cpp)
list(APPEND RADICAL_BOX2D_SOURCES ${RADICAL_B2_COPY}/src/dynamics/b2_mouse_joint.cpp)

# No-pair sensor proxies: b2World::SetSensorPairs(false) keeps sensor fixtures in the broad-phase tree (queries and
# ray casts find them) but out of pair finding, for a contact filter that rejects every pair with a sensor (Radical's
# triggers: world.cpp tests their overlaps itself). Box2D otherwise re-queries every moved sensor each step and hands
# each overlap to the filter only to drop it.
radical_box2d_read(RADICAL_B2_B2_DYNAMIC_TREE_H include/box2d/b2_dynamic_tree.h)
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_H include/box2d/b2_dynamic_tree.h
  "\tbool moved;"
  "\tbool moved;\n\n\t// Radical: a leaf that never forms broad-phase pairs (b2BroadPhase::SetProxyNoPairs).\n\tbool noPairs;")
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_H include/box2d/b2_dynamic_tree.h
  "\tvoid ClearMoved(int32 proxyId);"
  "\tvoid ClearMoved(int32 proxyId);\n\tbool IsNoPairs(int32 proxyId) const;\n\tvoid SetNoPairs(int32 proxyId, bool flag);")
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_H include/box2d/b2_dynamic_tree.h
  "inline const b2AABB& b2DynamicTree::GetFatAABB(int32 proxyId) const"
  "inline bool b2DynamicTree::IsNoPairs(int32 proxyId) const\n{\n\treturn m_nodes[proxyId].noPairs;\n}\n\ninline void b2DynamicTree::SetNoPairs(int32 proxyId, bool flag)\n{\n\tm_nodes[proxyId].noPairs = flag;\n}\n\ninline const b2AABB& b2DynamicTree::GetFatAABB(int32 proxyId) const")
# Layer-pruned queries: each tree node keeps the layers (GameObject.layer, which Radical keeps in a fixture's filter
# groupIndex) of the solid and of the sensor fixtures below it, and a query callback that has
# LayersPass(solidLayers, sensorLayers) skips every subtree none of whose fixtures it can take. A Physics2D query's
# box is often arena-wide while most fixtures in it are on layers its ContactFilter2D leaves out; without this each
# of them is reached and rejected one by one, a chain of dependent loads (tree leaf, proxy, fixture) that costs the
# PS Vita's CPU a cache miss or more apiece. Box2D's own queries (pair finding, b2World's) have no LayersPass and walk
# the tree as before.
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_H include/box2d/b2_dynamic_tree.h
  "\tb2AABB aabb;\n\n\tvoid* userData;"
  "\tb2AABB aabb;\n\n\t// Radical: bit n set when a solid (sensor) fixture on layer n is at or below this node (b2DynamicTree::SetQueryLayers).\n\tuint32 solidLayers;\n\tuint32 sensorLayers;\n\n\tvoid* userData;")
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_H include/box2d/b2_dynamic_tree.h
  "\tvoid SetNoPairs(int32 proxyId, bool flag);"
  "\tvoid SetNoPairs(int32 proxyId, bool flag);\n\n\t/// Radical: a leaf's layer bits (a solid fixture's or a sensor's), carried up to the root.\n\tvoid SetQueryLayers(int32 proxyId, uint32 solidLayers, uint32 sensorLayers);")
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_H include/box2d/b2_dynamic_tree.h
  "inline bool b2DynamicTree::IsNoPairs(int32 proxyId) const"
  "/// Radical: whether a query callback can take anything below `node`: its LayersPass(solidLayers, sensorLayers) when\n/// it has one, else always.\ntemplate <typename T>\ninline auto b2QueryLayersPass(T* callback, const b2TreeNode* node, int)\n\t-> decltype(bool(callback->LayersPass(node->solidLayers, node->sensorLayers)))\n{\n\treturn callback->LayersPass(node->solidLayers, node->sensorLayers);\n}\n\ntemplate <typename T>\ninline bool b2QueryLayersPass(T*, const b2TreeNode*, long)\n{\n\treturn true;\n}\n\n/// Radical: optional start-point AABB for single-walk raycasts with queriesStartInColliders. Nodes overlapping this\n/// box bypass ray-segment separating-axis pruning so start-in hits on a fat AABB boundary cannot be dropped by\n/// float32 cancellation.\ntemplate <typename T>\ninline auto b2RayCastStartBox(T* callback, b2AABB& out, int)\n\t-> decltype(bool(callback->StartBox(out)))\n{\n\treturn callback->StartBox(out);\n}\n\ntemplate <typename T>\ninline bool b2RayCastStartBox(T*, b2AABB&, long)\n{\n\treturn false;\n}\n\ninline void b2DynamicTree::SetQueryLayers(int32 proxyId, uint32 solidLayers, uint32 sensorLayers)\n{\n\tb2TreeNode* leaf = m_nodes + proxyId;\n\tif (leaf->solidLayers == solidLayers && leaf->sensorLayers == sensorLayers)\n\t{\n\t\treturn;\n\t}\n\n\tleaf->solidLayers = solidLayers;\n\tleaf->sensorLayers = sensorLayers;\n\tfor (int32 index = leaf->parent; index != b2_nullNode; index = m_nodes[index].parent)\n\t{\n\t\tconst b2TreeNode* child1 = m_nodes + m_nodes[index].child1;\n\t\tconst b2TreeNode* child2 = m_nodes + m_nodes[index].child2;\n\t\tm_nodes[index].solidLayers = child1->solidLayers | child2->solidLayers;\n\t\tm_nodes[index].sensorLayers = child1->sensorLayers | child2->sensorLayers;\n\t}\n}\n\ninline bool b2DynamicTree::IsNoPairs(int32 proxyId) const")
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_H include/box2d/b2_dynamic_tree.h
  "\t\tif (b2TestOverlap(node->aabb, aabb))"
  "\t\tif (b2TestOverlap(node->aabb, aabb) && b2QueryLayersPass(callback, node, 0))")
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_H include/box2d/b2_dynamic_tree.h
  "\t// Build a bounding box for the segment.\n\tb2AABB segmentAABB;\n\t{\n\t\tb2Vec2 t = p1 + maxFraction * (p2 - p1);\n\t\tsegmentAABB.lowerBound = b2Min(p1, t);\n\t\tsegmentAABB.upperBound = b2Max(p1, t);\n\t}"
  "\t// Build a bounding box for the segment.\n\tb2AABB startBox;\n\tconst bool hasStartBox = b2RayCastStartBox(callback, startBox, 0);\n\tb2AABB segmentAABB;\n\tb2AABB queryAABB;\n\t{\n\t\tb2Vec2 t = p1 + maxFraction * (p2 - p1);\n\t\tsegmentAABB.lowerBound = b2Min(p1, t);\n\t\tsegmentAABB.upperBound = b2Max(p1, t);\n\t\tqueryAABB = segmentAABB;\n\t\tif (hasStartBox)\n\t\t{\n\t\t\tqueryAABB.Combine(startBox);\n\t\t}\n\t}")
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_H include/box2d/b2_dynamic_tree.h
  "\t\tif (b2TestOverlap(node->aabb, segmentAABB) == false)\n\t\t{\n\t\t\tcontinue;\n\t\t}\n\n\t\t// Separating axis for segment (Gino, p80).\n\t\t// |dot(v, p1 - c)| > dot(|v|, h)\n\t\tb2Vec2 c = node->aabb.GetCenter();\n\t\tb2Vec2 h = node->aabb.GetExtents();\n\t\tfloat separation = b2Abs(b2Dot(v, p1 - c)) - b2Dot(abs_v, h);\n\t\tif (separation > 0.0f)\n\t\t{\n\t\t\tcontinue;\n\t\t}"
  "\t\tif (b2TestOverlap(node->aabb, queryAABB) == false || b2QueryLayersPass(callback, node, 0) == false)\n\t\t{\n\t\t\tcontinue;\n\t\t}\n\n\t\tif (!hasStartBox || b2TestOverlap(node->aabb, startBox) == false)\n\t\t{\n\t\t\tif (hasStartBox && b2TestOverlap(node->aabb, segmentAABB) == false)\n\t\t\t{\n\t\t\t\tcontinue;\n\t\t\t}\n\n\t\t\t// Separating axis for segment (Gino, p80).\n\t\t\t// |dot(v, p1 - c)| > dot(|v|, h)\n\t\t\tb2Vec2 c = node->aabb.GetCenter();\n\t\t\tb2Vec2 h = node->aabb.GetExtents();\n\t\t\tfloat separation = b2Abs(b2Dot(v, p1 - c)) - b2Dot(abs_v, h);\n\t\t\tif (separation > 0.0f)\n\t\t\t{\n\t\t\t\tcontinue;\n\t\t\t}\n\t\t}")
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_H include/box2d/b2_dynamic_tree.h
  "\t\t\t\t// Update segment bounding box.\n\t\t\t\tmaxFraction = value;\n\t\t\t\tb2Vec2 t = p1 + maxFraction * (p2 - p1);\n\t\t\t\tsegmentAABB.lowerBound = b2Min(p1, t);\n\t\t\t\tsegmentAABB.upperBound = b2Max(p1, t);"
  "\t\t\t\t// Update segment bounding box.\n\t\t\t\tmaxFraction = value;\n\t\t\t\tb2Vec2 t = p1 + maxFraction * (p2 - p1);\n\t\t\t\tsegmentAABB.lowerBound = b2Min(p1, t);\n\t\t\t\tsegmentAABB.upperBound = b2Max(p1, t);\n\t\t\t\tqueryAABB = segmentAABB;\n\t\t\t\tif (hasStartBox)\n\t\t\t\t{\n\t\t\t\t\tqueryAABB.Combine(startBox);\n\t\t\t\t}")
radical_box2d_write(include/box2d/b2_dynamic_tree.h "${RADICAL_B2_B2_DYNAMIC_TREE_H}")
radical_box2d_read(RADICAL_B2_B2_DYNAMIC_TREE_CPP src/collision/b2_dynamic_tree.cpp)
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_CPP src/collision/b2_dynamic_tree.cpp
  "\tm_nodes[nodeId].moved = false;"
  "\tm_nodes[nodeId].moved = false;\n\tm_nodes[nodeId].noPairs = false;")
# A new node can be taken by every query until its layers are set; an inner node's layers are its children's, made
# again wherever Box2D makes its box from theirs.
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_CPP src/collision/b2_dynamic_tree.cpp
  "\tm_nodes[nodeId].noPairs = false;"
  "\tm_nodes[nodeId].noPairs = false;\n\tm_nodes[nodeId].solidLayers = ~0u;\n\tm_nodes[nodeId].sensorLayers = ~0u;")
radical_box2d_replace(RADICAL_B2_B2_DYNAMIC_TREE_CPP src/collision/b2_dynamic_tree.cpp
  "\tm_nodes[newParent].aabb.Combine(leafAABB, m_nodes[sibling].aabb);"
  "\tm_nodes[newParent].aabb.Combine(leafAABB, m_nodes[sibling].aabb);\n\tm_nodes[newParent].solidLayers = m_nodes[leaf].solidLayers | m_nodes[sibling].solidLayers;\n\tm_nodes[newParent].sensorLayers = m_nodes[leaf].sensorLayers | m_nodes[sibling].sensorLayers;")
set(RADICAL_B2_NODE "([A-Za-z0-9_]+->|m_nodes\\[[A-Za-z0-9_]+\\]\\.)")
set(RADICAL_B2_COMBINE "${RADICAL_B2_NODE}aabb\\.Combine\\(${RADICAL_B2_NODE}aabb, ${RADICAL_B2_NODE}aabb\\);")
# (Counted without the statement's semicolon, which would split a match in two as a CMake list.)
string(REGEX MATCHALL "${RADICAL_B2_NODE}aabb\\.Combine\\(${RADICAL_B2_NODE}aabb, ${RADICAL_B2_NODE}aabb\\)" RADICAL_B2_COMBINES
  "${RADICAL_B2_B2_DYNAMIC_TREE_CPP}")
list(LENGTH RADICAL_B2_COMBINES RADICAL_B2_COMBINE_COUNT)
# InsertLeaf's and RemoveLeaf's walks up, Balance's two rotations (four boxes each), RebuildBottomUp.
if(NOT RADICAL_B2_COMBINE_COUNT EQUAL 11)
  message(FATAL_ERROR "Box2D's b2_dynamic_tree.cpp changed (${RADICAL_B2_COMBINE_COUNT} node box combines, not 11): update runtime/physics2d/physics2d.cmake")
endif()
string(REGEX REPLACE "${RADICAL_B2_COMBINE}"
  "\\1aabb.Combine(\\2aabb, \\3aabb); \\1solidLayers = \\2solidLayers | \\3solidLayers; \\1sensorLayers = \\2sensorLayers | \\3sensorLayers;"
  RADICAL_B2_B2_DYNAMIC_TREE_CPP "${RADICAL_B2_B2_DYNAMIC_TREE_CPP}")
radical_box2d_write(src/collision/b2_dynamic_tree.cpp "${RADICAL_B2_B2_DYNAMIC_TREE_CPP}")
list(APPEND RADICAL_BOX2D_SOURCES ${RADICAL_B2_COPY}/src/collision/b2_dynamic_tree.cpp)
radical_box2d_read(RADICAL_B2_B2_BROAD_PHASE_H include/box2d/b2_broad_phase.h)
radical_box2d_replace(RADICAL_B2_B2_BROAD_PHASE_H include/box2d/b2_broad_phase.h
  "\tvoid TouchProxy(int32 proxyId);"
  "\tvoid TouchProxy(int32 proxyId);\n\n\t/// Radical: a proxy that never forms pairs. Moving it updates the tree (queries and ray casts still find it),\n\t/// but UpdatePairs neither queries with it nor reports it. Clearing the flag re-processes its pairs.\n\tvoid SetProxyNoPairs(int32 proxyId, bool flag);\n\n\t/// Radical: whether sensor fixtures form pairs (true by default; b2World::SetSensorPairs).\n\tvoid SetSensorPairs(bool flag) { m_sensorPairs = flag; }\n\tbool GetSensorPairs() const { return m_sensorPairs; }")
radical_box2d_replace(RADICAL_B2_B2_BROAD_PHASE_H include/box2d/b2_broad_phase.h
  "\tint32 m_queryProxyId;"
  "\tint32 m_queryProxyId;\n\n\tbool m_sensorPairs;")
radical_box2d_replace(RADICAL_B2_B2_BROAD_PHASE_H include/box2d/b2_broad_phase.h
  "\t\tif (m_queryProxyId == e_nullProxy)"
  "\t\tif (m_queryProxyId == e_nullProxy || m_tree.IsNoPairs(m_queryProxyId))")
radical_box2d_replace(RADICAL_B2_B2_BROAD_PHASE_H include/box2d/b2_broad_phase.h
  "\tbool GetSensorPairs() const { return m_sensorPairs; }"
  "\tbool GetSensorPairs() const { return m_sensorPairs; }\n\n\t/// Radical: a proxy's layer bits for layer-pruned queries (b2DynamicTree::SetQueryLayers).\n\tvoid SetProxyQueryLayers(int32 proxyId, uint32 solidLayers, uint32 sensorLayers) { m_tree.SetQueryLayers(proxyId, solidLayers, sensorLayers); }")
radical_box2d_write(include/box2d/b2_broad_phase.h "${RADICAL_B2_B2_BROAD_PHASE_H}")
radical_box2d_read(RADICAL_B2_B2_BROAD_PHASE_CPP src/collision/b2_broad_phase.cpp)
radical_box2d_replace(RADICAL_B2_B2_BROAD_PHASE_CPP src/collision/b2_broad_phase.cpp
  "\tm_proxyCount = 0;"
  "\tm_proxyCount = 0;\n\tm_sensorPairs = true;")
radical_box2d_replace(RADICAL_B2_B2_BROAD_PHASE_CPP src/collision/b2_broad_phase.cpp
  "\tif (buffer)"
  "\tif (buffer && m_tree.IsNoPairs(proxyId) == false)")
radical_box2d_replace(RADICAL_B2_B2_BROAD_PHASE_CPP src/collision/b2_broad_phase.cpp
  "void b2BroadPhase::TouchProxy(int32 proxyId)"
  "void b2BroadPhase::SetProxyNoPairs(int32 proxyId, bool flag)\n{\n\tif (m_tree.IsNoPairs(proxyId) == flag)\n\t{\n\t\treturn;\n\t}\n\n\tm_tree.SetNoPairs(proxyId, flag);\n\tif (flag == false)\n\t{\n\t\tBufferMove(proxyId);\n\t}\n}\n\nvoid b2BroadPhase::TouchProxy(int32 proxyId)")
radical_box2d_replace(RADICAL_B2_B2_BROAD_PHASE_CPP src/collision/b2_broad_phase.cpp
  "\tif (proxyId == m_queryProxyId)"
  "\tif (proxyId == m_queryProxyId || m_tree.IsNoPairs(proxyId))")
radical_box2d_write(src/collision/b2_broad_phase.cpp "${RADICAL_B2_B2_BROAD_PHASE_CPP}")
list(APPEND RADICAL_BOX2D_SOURCES ${RADICAL_B2_COPY}/src/collision/b2_broad_phase.cpp)
radical_box2d_read(RADICAL_B2_B2_FIXTURE_CPP src/dynamics/b2_fixture.cpp)
radical_box2d_replace(RADICAL_B2_B2_FIXTURE_CPP src/dynamics/b2_fixture.cpp
  "\t\tproxy->childIndex = i;"
  "\t\tproxy->childIndex = i;\n\t\tif (m_isSensor && broadPhase->GetSensorPairs() == false)\n\t\t{\n\t\t\tbroadPhase->SetProxyNoPairs(proxy->proxyId, true);\n\t\t}")
radical_box2d_replace(RADICAL_B2_B2_FIXTURE_CPP src/dynamics/b2_fixture.cpp
  "\t\tm_isSensor = sensor;"
  "\t\tm_isSensor = sensor;\n\n\t\tb2BroadPhase* broadPhase = &m_body->GetWorld()->m_contactManager.m_broadPhase;\n\t\tconst bool noPairs = m_isSensor && broadPhase->GetSensorPairs() == false;\n\t\tfor (int32 i = 0; i < m_proxyCount; ++i)\n\t\t{\n\t\t\tbroadPhase->SetProxyNoPairs(m_proxies[i].proxyId, noPairs);\n\t\t}")
# A fixture's proxies get its layer bits when they are made (a body enabled again makes them again) and when its
# sensor flag or filter changes; b2Fixture::RefreshQueryLayers after groupIndex is written in place.
radical_box2d_replace(RADICAL_B2_B2_FIXTURE_CPP src/dynamics/b2_fixture.cpp
  "\t\tproxy->childIndex = i;"
  "\t\tproxy->childIndex = i;\n\t\tconst uint32 layerBit = 1u << (uint32(m_filter.groupIndex) & 31u);\n\t\tbroadPhase->SetProxyQueryLayers(proxy->proxyId, m_isSensor ? 0u : layerBit, m_isSensor ? layerBit : 0u);")
radical_box2d_replace(RADICAL_B2_B2_FIXTURE_CPP src/dynamics/b2_fixture.cpp
  "\t\t\tbroadPhase->SetProxyNoPairs(m_proxies[i].proxyId, noPairs);\n\t\t}"
  "\t\t\tbroadPhase->SetProxyNoPairs(m_proxies[i].proxyId, noPairs);\n\t\t}\n\t\tRefreshQueryLayers();")
radical_box2d_replace(RADICAL_B2_B2_FIXTURE_CPP src/dynamics/b2_fixture.cpp
  "\tm_filter = filter;\n\n\tRefilter();\n}"
  "\tm_filter = filter;\n\n\tRefilter();\n\tRefreshQueryLayers();\n}\n\nvoid b2Fixture::RefreshQueryLayers()\n{\n\tif (m_body == nullptr)\n\t{\n\t\treturn;\n\t}\n\n\tb2BroadPhase* broadPhase = &m_body->GetWorld()->m_contactManager.m_broadPhase;\n\tconst uint32 layerBit = 1u << (uint32(m_filter.groupIndex) & 31u);\n\tfor (int32 i = 0; i < m_proxyCount; ++i)\n\t{\n\t\tbroadPhase->SetProxyQueryLayers(m_proxies[i].proxyId, m_isSensor ? 0u : layerBit, m_isSensor ? layerBit : 0u);\n\t}\n}")
# Refilter() touches proxies so new pairs can be created, so mark m_newContacts so the next b2World::Step() runs
# FindNewContacts() before Collide() (matches Unity: Physics2D.IgnoreCollision(..., false) fires CollisionEnter on
# the same step, not one step late; conformance probe physics2d-ignore-collision).
radical_box2d_replace(RADICAL_B2_B2_FIXTURE_CPP src/dynamics/b2_fixture.cpp
  "\tfor (int32 i = 0; i < m_proxyCount; ++i)\n\t{\n\t\tbroadPhase->TouchProxy(m_proxies[i].proxyId);\n\t}"
  "\tfor (int32 i = 0; i < m_proxyCount; ++i)\n\t{\n\t\tbroadPhase->TouchProxy(m_proxies[i].proxyId);\n\t}\n\tif (m_proxyCount > 0)\n\t{\n\t\tworld->m_newContacts = true;\n\t}")
radical_box2d_read(RADICAL_B2_B2_FIXTURE_H include/box2d/b2_fixture.h)
radical_box2d_replace(RADICAL_B2_B2_FIXTURE_H include/box2d/b2_fixture.h
  "\tvoid Refilter();"
  "\tvoid Refilter();\n\n\t/// Radical: give this fixture's proxies its layer (the filter's groupIndex) and sensor flag again, for\n\t/// layer-pruned queries (b2DynamicTree::SetQueryLayers). Call after writing groupIndex in place.\n\tvoid RefreshQueryLayers();")
radical_box2d_write(include/box2d/b2_fixture.h "${RADICAL_B2_B2_FIXTURE_H}")
radical_box2d_write(src/dynamics/b2_fixture.cpp "${RADICAL_B2_B2_FIXTURE_CPP}")
list(APPEND RADICAL_BOX2D_SOURCES ${RADICAL_B2_COPY}/src/dynamics/b2_fixture.cpp)
radical_box2d_read(RADICAL_B2_B2_WORLD_H include/box2d/b2_world.h)
radical_box2d_replace(RADICAL_B2_B2_WORLD_H include/box2d/b2_world.h
  "\tvoid SetContinuousPhysics(bool flag) { m_continuousPhysics = flag; }"
  "\tvoid SetContinuousPhysics(bool flag) { m_continuousPhysics = flag; }\n\n\t/// Radical: whether sensor fixtures form broad-phase pairs (true by default). Pass false when the contact filter\n\t/// rejects every pair with a sensor: their proxies then stay out of pair finding (queries and ray casts still\n\t/// find them).\n\tvoid SetSensorPairs(bool flag);\n\tbool GetSensorPairs() const { return m_contactManager.m_broadPhase.GetSensorPairs(); }")
radical_box2d_write(include/box2d/b2_world.h "${RADICAL_B2_B2_WORLD_H}")
radical_box2d_replace(RADICAL_B2_WORLD src/dynamics/b2_world.cpp
  "b2World::~b2World()"
  "void b2World::SetSensorPairs(bool flag)\n{\n\tb2BroadPhase* broadPhase = &m_contactManager.m_broadPhase;\n\tif (broadPhase->GetSensorPairs() == flag)\n\t{\n\t\treturn;\n\t}\n\n\tbroadPhase->SetSensorPairs(flag);\n\tfor (b2Body* b = m_bodyList; b; b = b->m_next)\n\t{\n\t\tfor (b2Fixture* f = b->m_fixtureList; f; f = f->m_next)\n\t\t{\n\t\t\tif (f->m_isSensor == false)\n\t\t\t{\n\t\t\t\tcontinue;\n\t\t\t}\n\n\t\t\tfor (int32 i = 0; i < f->m_proxyCount; ++i)\n\t\t\t{\n\t\t\t\tbroadPhase->SetProxyNoPairs(f->m_proxies[i].proxyId, flag == false);\n\t\t\t}\n\t\t}\n\t}\n}\n\nb2World::~b2World()")
radical_box2d_write(src/dynamics/b2_world.cpp "${RADICAL_B2_WORLD}")
list(APPEND RADICAL_BOX2D_SOURCES ${RADICAL_B2_COPY}/src/dynamics/b2_world.cpp)
# Unclamped MovePosition / MoveRotation: Box2D's island integration clamps h*v to b2_maxTranslation (2.0) and h*w to
# b2_maxRotation (pi/2). Unity's Rigidbody2D.MovePosition / MoveRotation reach their target in one step even beyond
# those limits (verified in conformance probe physics2d-core), while normal velocities remain clamped.
radical_box2d_read(RADICAL_B2_BODY_H include/box2d/b2_body.h)
radical_box2d_replace(RADICAL_B2_BODY_H include/box2d/b2_body.h
  "\tvoid SetBullet(bool flag);"
  "\tvoid SetBullet(bool flag);\n\n\t/// Radical: skip b2_maxTranslation / b2_maxRotation clamping during this step (MovePosition / MoveRotation).\n\tvoid SetUnclampedMove(bool translation, bool rotation)\n\t{\n\t\tif (translation) m_flags |= e_unclampedTranslationFlag;\n\t\telse m_flags &= ~e_unclampedTranslationFlag;\n\t\tif (rotation) m_flags |= e_unclampedRotationFlag;\n\t\telse m_flags &= ~e_unclampedRotationFlag;\n\t}")
radical_box2d_replace(RADICAL_B2_BODY_H include/box2d/b2_body.h
  "\t\te_toiFlag\t\t\t= 0x0040"
  "\t\te_toiFlag\t\t\t= 0x0040,\n\t\te_unclampedTranslationFlag\t= 0x0080,\n\t\te_unclampedRotationFlag\t\t= 0x0100")
radical_box2d_write(include/box2d/b2_body.h "${RADICAL_B2_BODY_H}")
radical_box2d_read(RADICAL_B2_ISLAND_CPP src/dynamics/b2_island.cpp)
radical_box2d_replace(RADICAL_B2_ISLAND_CPP src/dynamics/b2_island.cpp
  "\t\t// Check for large velocities\n\t\tb2Vec2 translation = h * v;\n\t\tif (b2Dot(translation, translation) > b2_maxTranslationSquared)\n\t\t{\n\t\t\tfloat ratio = b2_maxTranslation / translation.Length();\n\t\t\tv *= ratio;\n\t\t}\n\n\t\tfloat rotation = h * w;\n\t\tif (rotation * rotation > b2_maxRotationSquared)\n\t\t{\n\t\t\tfloat ratio = b2_maxRotation / b2Abs(rotation);\n\t\t\tw *= ratio;\n\t\t}\n\n\t\t// Integrate\n\t\tc += h * v;\n\t\ta += h * w;\n\n\t\tm_positions[i].c = c;\n\t\tm_positions[i].a = a;\n\t\tm_velocities[i].v = v;\n\t\tm_velocities[i].w = w;\n\t}\n\n\t// Solve position constraints"
  "\t\t// Check for large velocities\n\t\tb2Vec2 translation = h * v;\n\t\tif (!(m_bodies[i]->m_flags & b2Body::e_unclampedTranslationFlag) && b2Dot(translation, translation) > b2_maxTranslationSquared)\n\t\t{\n\t\t\tfloat ratio = b2_maxTranslation / translation.Length();\n\t\t\tv *= ratio;\n\t\t}\n\n\t\tfloat rotation = h * w;\n\t\tif (!(m_bodies[i]->m_flags & b2Body::e_unclampedRotationFlag) && rotation * rotation > b2_maxRotationSquared)\n\t\t{\n\t\t\tfloat ratio = b2_maxRotation / b2Abs(rotation);\n\t\t\tw *= ratio;\n\t\t}\n\n\t\t// Integrate\n\t\tc += h * v;\n\t\ta += h * w;\n\n\t\tm_positions[i].c = c;\n\t\tm_positions[i].a = a;\n\t\tm_velocities[i].v = v;\n\t\tm_velocities[i].w = w;\n\t}\n\n\t// Solve position constraints")
radical_box2d_replace(RADICAL_B2_ISLAND_CPP src/dynamics/b2_island.cpp
  "\t\t// Check for large velocities\n\t\tb2Vec2 translation = h * v;\n\t\tif (b2Dot(translation, translation) > b2_maxTranslationSquared)\n\t\t{\n\t\t\tfloat ratio = b2_maxTranslation / translation.Length();\n\t\t\tv *= ratio;\n\t\t}\n\n\t\tfloat rotation = h * w;\n\t\tif (rotation * rotation > b2_maxRotationSquared)\n\t\t{\n\t\t\tfloat ratio = b2_maxRotation / b2Abs(rotation);\n\t\t\tw *= ratio;\n\t\t}\n\n\t\t// Integrate\n\t\tc += h * v;\n\t\ta += h * w;\n\n\t\tm_positions[i].c = c;\n\t\tm_positions[i].a = a;\n\t\tm_velocities[i].v = v;\n\t\tm_velocities[i].w = w;\n\n\t\t// Sync bodies"
  "\t\t// Check for large velocities\n\t\tb2Vec2 translation = h * v;\n\t\tif (!(m_bodies[i]->m_flags & b2Body::e_unclampedTranslationFlag) && b2Dot(translation, translation) > b2_maxTranslationSquared)\n\t\t{\n\t\t\tfloat ratio = b2_maxTranslation / translation.Length();\n\t\t\tv *= ratio;\n\t\t}\n\n\t\tfloat rotation = h * w;\n\t\tif (!(m_bodies[i]->m_flags & b2Body::e_unclampedRotationFlag) && rotation * rotation > b2_maxRotationSquared)\n\t\t{\n\t\t\tfloat ratio = b2_maxRotation / b2Abs(rotation);\n\t\t\tw *= ratio;\n\t\t}\n\n\t\t// Integrate\n\t\tc += h * v;\n\t\ta += h * w;\n\n\t\tm_positions[i].c = c;\n\t\tm_positions[i].a = a;\n\t\tm_velocities[i].v = v;\n\t\tm_velocities[i].w = w;\n\n\t\t// Sync bodies")
radical_box2d_write(src/dynamics/b2_island.cpp "${RADICAL_B2_ISLAND_CPP}")
list(REMOVE_ITEM RADICAL_BOX2D_SOURCES ${box2d_SOURCE_DIR}/src/dynamics/b2_island.cpp)
list(APPEND RADICAL_BOX2D_SOURCES ${RADICAL_B2_COPY}/src/dynamics/b2_island.cpp)

add_library(radical_box2d STATIC ${RADICAL_BOX2D_SOURCES})
target_include_directories(radical_box2d SYSTEM PUBLIC ${RADICAL_B2_COPY}/include)
target_include_directories(radical_box2d PRIVATE ${box2d_SOURCE_DIR}/src ${box2d_SOURCE_DIR}/src/dynamics)
# Release asserts off (b2Assert is assert): the colliders Radical builds are checked before Box2D sees them
# (physics2d/geometry.h).
target_compile_definitions(radical_box2d PRIVATE NDEBUG)
target_link_libraries(radical_box2d PUBLIC radical_det_math)
target_link_libraries(radical_runtime PUBLIC radical_box2d)

target_sources(radical_runtime PRIVATE
  runtime/physics2d/geometry.cpp
  runtime/physics2d/world.cpp
  runtime/physics2d/query.cpp
  runtime/physics2d/load.cpp
  runtime/physics2d/animated.cpp
  runtime/bindings/physics2d.cpp
)
