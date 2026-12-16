The editor requests legacy deferred lighting on a perspective camera facing a quad
with only `PrePassBase` and `PrePassFinal`. Unity 6 converts the camera to Forward
when building the player. The centre pixel stays red (the camera clear). A normal
pass would be olive and the equal-depth final pass with no LDR lights would be cyan.
The native lighting test covers players that retain the legacy camera path.
