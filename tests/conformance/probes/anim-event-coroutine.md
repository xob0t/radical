An AnimationEvent naming a method that returns `IEnumerator` runs as a coroutine (its body goes on after the first
yield), and `StartCoroutine(string)` on such a method; frames are counted from each call's own
