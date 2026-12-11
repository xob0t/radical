// One of the exec-order probe's logging scripts (ExecOrderLog.cs): the attribute only, negative.
using UnityEngine;

namespace RadicalConformance
{
    [DefaultExecutionOrder(-200)]
    public class ExecOrderNeg200 : ExecOrderLog { }
}
