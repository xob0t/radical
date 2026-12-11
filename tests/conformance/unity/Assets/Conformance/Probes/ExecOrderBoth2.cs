// One of the exec-order probe's logging scripts (ExecOrderLog.cs): the attribute (150) and the script data's order
// (-150, ExecOrderSetup sets it).
using UnityEngine;

namespace RadicalConformance
{
    [DefaultExecutionOrder(150)]
    public class ExecOrderBoth2 : ExecOrderLog { }
}
