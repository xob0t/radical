How a script's execution order is decided and what it orders, with scripts whose order comes from
`[DefaultExecutionOrder]` (negative, positive, 0; on the class itself, on a concrete base or an abstract one, or
overridden by the class), from the script data (the Script Execution Order settings, which the build writes into the
MonoScripts), or from both, each kind twice: `load` an additive load of a scene of their own, `activate` an inactive
tree activated from Update, `instantiate` a prefab instantiated, `add` AddComponent of each kind in an order unlike
theirs, `enable` disabled scripts whose order comes from the script data enabled one by one in an order unlike theirs.
Unity's rules: the player's MonoScript holds only the settings' order (0 for a class that has none), and
`[DefaultExecutionOrder]` is read from the class at run time, its own or the nearest base's; the settings' order wins
when there is one (-150 over the attribute's 150, 70 over -30). That order sorts Awake/OnEnable of a load or an
activation, and the FixedUpdate, Update and LateUpdate lists; scripts of one order keep the rules of `start-order` (file
order for a load, instance ID for an activation, the order made for clones). AddComponent takes the class's order too.
Start runs in the order the scripts were first enabled, not re-sorted by execution order: scripts added by AddComponent
start in the order they were added, scripts enabled one by one in the order enabled
