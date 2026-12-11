// One of the exec-order probe's logging scripts (ExecOrderLog.cs): its own attribute (50) over its base's
// (ExecOrderBase, -50).
using UnityEngine;

namespace RadicalConformance
{
    [DefaultExecutionOrder(50)]
    public class ExecOrderOverride : ExecOrderBase { }
}
