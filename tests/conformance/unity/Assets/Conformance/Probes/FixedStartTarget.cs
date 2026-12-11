// A fixed-start script with a FixedUpdate (FixedStartLog.cs).
namespace RadicalConformance
{
    public class FixedStartTarget : FixedStartLog
    {
        void FixedUpdate() { Log("fixed"); }
    }
}
