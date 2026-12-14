using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("particle-exit")]
    public class ParticleExitProbe : Probe
    {
        readonly ParticleSystem[] systems = new ParticleSystem[4];
        ParticleSystem current;
        GameObject pool;
        bool deactivating;

        public override int Frames { get { return 6; } }

        void Awake()
        {
            Physics2D.callbacksOnDisable = true;
            gameObject.AddComponent<Rigidbody2D>().gravityScale = 0f;
            gameObject.AddComponent<BoxCollider2D>();
            pool = new GameObject("pool");
            pool.SetActive(false);
            for (int i = 0; i < systems.Length; i++)
            {
                var go = new GameObject("victim");
                go.SetActive(false);
                go.transform.position = transform.position;
                bool particlesFirst = i % 2 == 0;
                if (particlesFirst) systems[i] = go.AddComponent<ParticleSystem>();
                if (i >= 2) go.AddComponent<Rigidbody2D>().bodyType = RigidbodyType2D.Static;
                go.AddComponent<BoxCollider2D>().isTrigger = true;
                if (!particlesFirst) systems[i] = go.AddComponent<ParticleSystem>();
                var emission = systems[i].emission;
                emission.rateOverTime = 0f;
                go.SetActive(true);
            }
        }

        void Record(string phase)
        {
            Conf.Begin(phase);
            Conf.Add("inCall", Conf.B(deactivating));
            Conf.Add("active", Conf.B(current.gameObject.activeInHierarchy));
            Conf.Add("playing", Conf.B(current.isPlaying));
            Conf.Add("alive", Conf.B(current.IsAlive()));
            Conf.Add("count", current.particleCount);
            Conf.End();
        }

        void OnTriggerExit2D(Collider2D other)
        {
            if (!Conf.Done && current != null && other.gameObject == current.gameObject) Record("exit");
        }

        protected override void Step()
        {
            if (Frame != 4) return;
            for (int i = 0; i < systems.Length; i++)
            {
                current = systems[i];
                Conf.Line((i < 2 ? "SetActive " : "SetParent ") + (i % 2 == 0 ? "particles-first" : "physics-first"));
                current.Emit(7);
                Record("before");
                deactivating = true;
                if (i < 2) current.gameObject.SetActive(false);
                else current.transform.SetParent(pool.transform, false);
                deactivating = false;
                Record("after");
            }
            Finish();
        }
    }
}
