// One of the exec-order probe's logging scripts (ExecOrderLog.cs): the attribute with 0 (ties with ExecOrderNone).
using UnityEngine;

namespace RadicalConformance
{
    [DefaultExecutionOrder(0)]
    public class ExecOrderZero : ExecOrderLog { }
}
