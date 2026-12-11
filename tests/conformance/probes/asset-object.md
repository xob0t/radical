A prefab asset seen through a reference (not an instance): `activeSelf`, `activeInHierarchy` of its root and child, its
scripts' `enabled` and `isActiveAndEnabled`, `GetComponent(s)InChildren` with and without inactive objects, and
`SendMessage` (with and without a receiver required), `BroadcastMessage` and `SendMessageUpwards` sent to it: whether
its scripts wake or get the messages
