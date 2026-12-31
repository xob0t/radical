"""Radical sources that feed a dn2cpp GameAssembly, shared by the test and port runners."""

BRIDGE_INPUTS = ("runtime/dn2cpp", "runtime/core/mutex.h", "runtime/core/thread_sema.h", "runtime/core/cond_var.h")
GA_INPUTS = (*BRIDGE_INPUTS, "runtime/scripting/il2cpp_api.h", "tools/recovered", "tools/dn2cpp-radical",
             "tools/api.json", "tools/port_locate.py")
