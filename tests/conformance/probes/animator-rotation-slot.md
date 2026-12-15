An AnimatorController mixes a quaternion rotation clip (`m_LocalRotation`, `customType = 0`) and an Euler
rotation clip (`localEulerAnglesRaw`, `customType = 4/14`) on the same child Transform with Write Defaults
enabled. Both bindings must share one Rotation slot: playing the quaternion state drives the Transform to 0
degrees without being overwritten back to the 90-degree rest rotation by the inactive Euler binding,
cross-fading to the Euler state blends smoothly to 45 degrees, and playing an unkeyed Write Defaults state
restores the 90-degree rest rotation.
