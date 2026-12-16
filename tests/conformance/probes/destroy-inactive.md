Queue destruction while a script is inactive, then activate its object during the same Update. Compare
component and hierarchy destruction, a previously active script, an explicit re-enable and a delayed destroy.
Check the enabled state immediately and record each script's callbacks through the following frame.
