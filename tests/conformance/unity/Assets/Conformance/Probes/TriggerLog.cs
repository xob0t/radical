// The physics2d probe's trigger message logger (Physics2DProbe.cs).
using UnityEngine;

namespace RadicalConformance
{
    public class TriggerLog : MonoBehaviour
    {
        void Log(string what, Collider2D other)
        {
            Conf.Begin("trigger");
            Conf.Add("step", Physics2DProbe.Instance.StepCount);
            Conf.Add("event", what);
            Conf.Add("other", other.name);
            Conf.Add("x", Conf.P(GetComponent<Rigidbody2D>().position.x));
            Conf.End();
        }

        void OnTriggerEnter2D(Collider2D other) { Log("enter", other); }
        void OnTriggerStay2D(Collider2D other) { Log("stay", other); }
        void OnTriggerExit2D(Collider2D other) { Log("exit", other); }
    }
}
