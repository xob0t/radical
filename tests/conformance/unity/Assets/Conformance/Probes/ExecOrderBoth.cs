// One of the exec-order probe's logging scripts (ExecOrderLog.cs): the attribute (-30) and the script data's order (70,
// ExecOrderSetup sets it).
using UnityEngine;

namespace RadicalConformance
{
    [DefaultExecutionOrder(-30)]
    public class ExecOrderBoth : ExecOrderLog { }
}
