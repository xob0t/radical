using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("particle-exit-callback")]
    public class ParticleExitCallbackProbe : Probe
    {
        GameObject root, pool;
        ParticleSystem ps;
        bool inside;
        public override int Frames { get { return 8; } }

        void Visitor(float x, float y, bool falling)
        {
            var go = new GameObject("visitor");
            go.transform.position = new Vector3(x, y, 0);
            var body = go.AddComponent<Rigidbody2D>();
            body.gravityScale = falling ? 1f : 0f;
            body.sleepMode = RigidbodySleepMode2D.NeverSleep;
            go.AddComponent<BoxCollider2D>();
            go.AddComponent<ParticleExitReceiver>().probe = this;
        }

        void Awake()
        {
            string c = Conf.Case;
            Physics2D.callbacksOnDisable = true;
            pool = new GameObject("pool");
            pool.SetActive(false);
            root = new GameObject("root");
            root.SetActive(false);
            // Same contact pair layout, opposite collider creation orders. The child exits first.
            if (c.Contains("dual"))
            {
                if (c != "dual-reverse") root.AddComponent<BoxCollider2D>().isTrigger = true;
                var child = new GameObject("child");
                child.transform.SetParent(root.transform, false);
                child.AddComponent<BoxCollider2D>().isTrigger = true;
                ps = child.AddComponent<ParticleSystem>();
                if (c == "dual-reverse") root.AddComponent<BoxCollider2D>().isTrigger = true;
                Visitor(0, 0, false);
            }
            else if (c.Contains("mixed"))
            {
                // Two visitors, each touching only one collider on the root.
                bool reverse = c == "mixed-reverse";
                var a = root.AddComponent<BoxCollider2D>();
                a.isTrigger = reverse;
                a.offset = new Vector2(reverse ? 4 : 0, 0);
                ps = root.AddComponent<ParticleSystem>();
                var b = root.AddComponent<BoxCollider2D>();
                b.isTrigger = !reverse;
                b.offset = new Vector2(reverse ? 0 : 4, 0);
                Visitor(0, 0.99f, true);
                Visitor(4, 0, false);
            }
            else
            {
                if (c.Contains("early")) ps = root.AddComponent<ParticleSystem>();
                root.AddComponent<BoxCollider2D>().isTrigger = true;
                if (ps == null) ps = root.AddComponent<ParticleSystem>();
                Visitor(0, 0, false);
            }
            var emission = ps.emission;
            emission.rateOverTime = 0f;
            if (c.Contains("pool"))
            {
                var main = ps.main;
                main.playOnAwake = !c.Contains("manual");
                main.stopAction = ParticleSystemStopAction.Disable;
            }
            root.SetActive(true);
            if (c.Contains("manual")) ps.Play(false);
        }

        void State(string label)
        {
            if (ps == null) { Conf.Line(label + " destroyed"); return; }
            Conf.Begin(label);
            Conf.Add("inCall", Conf.B(inside));
            Conf.Add("active", Conf.B(ps.gameObject.activeInHierarchy));
            Conf.Add("playing", Conf.B(ps.isPlaying));
            Conf.Add("alive", Conf.B(ps.IsAlive()));
            Conf.Add("count", ps.particleCount);
            Conf.Add("paused", Conf.B(ps.isPaused));
            Conf.Add("loop", Conf.B(ps.main.loop));
            if (Conf.Case.Contains("pool")) Conf.Add("emitting", Conf.B(ps.isEmitting));
            Conf.End();
        }

        public void Exit(string label)
        {
            if (!inside) return;
            State(label);
            string c = Conf.Case;
            if (c.Contains("loop")) { var main = ps.main; main.loop = false; }
            else if (c.Contains("emit")) ps.Emit(1);
            else if (c.Contains("pause")) ps.Pause(false);
            else if (c.Contains("stop")) ps.Stop(false, ParticleSystemStopBehavior.StopEmitting);
            else return;
            State("written");
        }

        protected override void Step()
        {
            if (Frame == 4)
            {
                ps.Emit(7);
                State("before");
                inside = true;
                if (Conf.Case.Contains("parent")) root.transform.SetParent(pool.transform, false);
                else root.SetActive(false);
                inside = false;
                State("after");
            }
            if (Conf.Case.Contains("pool"))
            {
                if (Frame == 5)
                {
                    ps.Play(false);
                    State("inactivePlay");
                    root.SetActive(true);
                    State("reuse");
                    if (Conf.Case.Contains("manual")) { ps.Play(false); State("play"); }
                }
                if (Frame == 6) { State("next"); ps.Stop(false, ParticleSystemStopBehavior.StopEmittingAndClear); }
                if (Frame == 7) { State("stopped"); Finish(); }
            }
            else if (Frame == 6) { State("later"); Finish(); }
        }
    }
}
