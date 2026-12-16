The default case requests cold, cached and missing text assets in Awake, then a cached asset in Update.
It checks when isDone changes, when waiting coroutines resume relative to completion handlers, which requests
finish during startup, and whether a late subscriber runs inline. Progress while pending depends on worker timing.

The hold case queues a resource behind an additive scene load held at 90% and checks the order after release.
