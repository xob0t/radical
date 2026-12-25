Checks core `Transform` hierarchy mutations (`SetParent` with active/inactive/rotated/non-uniform/negative-scale
parents, cycle rejection, `SetSiblingIndex`/`SetAsFirstSibling`/`SetAsLastSibling`/`GetSiblingIndex`, `Transform.Find`
paths/inactive/duplicates/empty, `DetachChildren`, `IsChildOf`, `Translate`/`Rotate` in self/world/relative space,
`LookAt` including collinear and zero-delta targets, and `hasChanged`), `GameObject`/`Component` lifecycle and queries
(nested `SetActive`, `Awake`/`OnEnable`/`OnDisable` ordering, `GetComponent*` / `GetComponents*` with `includeInactive`,
`List<T>` clearing, interfaces, and string names, `Instantiate` active/inactive/parent/pose/component, `CompareTag` and
`TagHandle`, `DontDestroyOnLoad`), `SendMessage`/`BroadcastMessage`/`SendMessageUpwards` (private/public/inherited,
parameterless/1-arg, disabled behaviours, and inactive objects), and coroutine scheduling order (`yield return null` vs
`WaitForSeconds`, target-time ordering of `WaitForSeconds`, and immediate same-frame parent resumption for `yield return
StartCoroutine(...)` / pre-started child coroutines).
