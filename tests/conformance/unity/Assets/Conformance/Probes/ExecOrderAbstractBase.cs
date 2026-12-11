// One of the exec-order probe's logging scripts (ExecOrderLog.cs): an abstract base with the attribute (-75);
// ExecOrderFromAbstract derives from it.
using UnityEngine;

namespace RadicalConformance
{
    [DefaultExecutionOrder(-75)]
    public abstract class ExecOrderAbstractBase : ExecOrderLog { }
}
