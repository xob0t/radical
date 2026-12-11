// One of the exec-order probe's logging scripts (ExecOrderLog.cs): the attribute (-50) on a class others derive from.
using UnityEngine;

namespace RadicalConformance
{
    [DefaultExecutionOrder(-50)]
    public class ExecOrderBase : ExecOrderLog { }
}
