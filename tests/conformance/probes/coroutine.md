`StartCoroutine` returns null for a coroutine that is over after its first step (it never yielded), and the `if (c ==
null) c = StartCoroutine(...)` restart that relies on it
