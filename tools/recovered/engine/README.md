# The repair engine

These seven C# 5 files are the IL repair engine that `build.py` compiles into the repair driver (`RecoveredRepairs.exe`)
with Radical's driver (`../repairs/*.cs`), a pack's rules and a pack's passes: `Engine.cs`, `Edit.cs`, `IL.cs`,
`Support.cs`, `Expr.cs`, `KnownBits.cs` and `Patterns.cs`. They are written against Mono.Cecil 0.10.0-beta6.

They are copied unchanged (line endings aside) from xob0t/t2d-no-fate-vita, `tools/downgrade/repairs/` at
`c0f095b`, under the MIT License below. That repo's `RepairsMain.cs`, `RewriterHook.cs` and `rules/` are not
copied: the driver picks the rules for each assembly, and rules are game knowledge, so they stay in each port.

A game pack that leaves `toolchain.engine` out gets this folder (docs/game-pack.md, "toolchain"). A pack whose rules
were written against another copy of the engine still names it there, and `--engine` on the command line wins over
both. The engine's files are part of the repair stage's provenance record by content, so switching between this copy
and another one with different contents makes the later stages run again.

Change these files only for a fix every port wants. A port that needs a different engine names its own copy in its
pack.

## License

```
MIT License

Copyright (c) 2026 xob0t

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
