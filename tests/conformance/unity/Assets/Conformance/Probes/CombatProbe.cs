using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("integration-combat")]
    public class CombatProbe : Probe
    {
        CombatHitbox m_hitbox;
        CombatDummy m_dummy;
        Transform m_pose;
        Coroutine m_expire;
        int m_reused;
        int m_cancelled;
        int m_expired;

        public override int Frames { get { return 36; } }

        void Awake()
        {
            Physics2D.gravity = Vector2.zero;
            m_pose = transform.Find("Body");

            var dummyGo = new GameObject("Dummy");
            dummyGo.transform.position = new Vector2(1.0f, 0f);
            var rb = dummyGo.AddComponent<Rigidbody2D>();
            rb.bodyType = RigidbodyType2D.Dynamic;
            rb.gravityScale = 0f;
            rb.linearDamping = 6f;
            rb.freezeRotation = true;
            rb.sleepMode = RigidbodySleepMode2D.NeverSleep;
            dummyGo.AddComponent<BoxCollider2D>().size = new Vector2(0.6f, 0.8f);
            m_dummy = dummyGo.AddComponent<CombatDummy>();
            m_dummy.Body = rb;

            var hitGo = new GameObject("Hitbox");
            hitGo.SetActive(false);
            hitGo.transform.position = new Vector2(1.2f, 0f);
            var hitRb = hitGo.AddComponent<Rigidbody2D>();
            hitRb.bodyType = RigidbodyType2D.Kinematic;
            hitRb.sleepMode = RigidbodySleepMode2D.NeverSleep;
            var col = hitGo.AddComponent<BoxCollider2D>();
            col.isTrigger = true;
            col.size = new Vector2(2.6f, 1.0f);
            m_hitbox = hitGo.AddComponent<CombatHitbox>();
            m_hitbox.Owner = this;
        }

        // Called by AnimationEvents on CombatCombo.anim (GameplaySetup.cs).
        void Strike(int window)
        {
            if (window > 0)
            {
                if (m_expire != null)
                {
                    StopCoroutine(m_expire);
                    m_expire = null;
                    m_cancelled++;
                }
                m_reused++;
                m_hitbox.Window = window;
                m_hitbox.HitThisWindow = false;
                m_hitbox.transform.position = m_dummy.transform.position;
                m_hitbox.gameObject.SetActive(true);
                Conf.Line("strike open window=" + window + " reused=" + m_reused +
                          " active=" + Conf.B(m_hitbox.gameObject.activeSelf));
                m_expire = StartCoroutine(ExpireHitbox(window, 0.14f));
            }
            else
            {
                if (m_expire != null)
                {
                    StopCoroutine(m_expire);
                    m_expire = null;
                    m_cancelled++;
                }
                m_hitbox.gameObject.SetActive(false);
                Conf.Line("strike close cancelled=" + m_cancelled +
                          " active=" + Conf.B(m_hitbox.gameObject.activeSelf));
            }
        }

        IEnumerator ExpireHitbox(int window, float seconds)
        {
            yield return new WaitForSeconds(seconds);
            m_expire = null;
            m_expired++;
            m_hitbox.gameObject.SetActive(false);
            Conf.Line("strike expire window=" + window + " expired=" + m_expired +
                      " active=" + Conf.B(m_hitbox.gameObject.activeSelf));
        }

        protected override void Step()
        {
            if (Frame >= 30) Finish();
        }

        void LateUpdate()
        {
            if (Frame % 5 != 0) return;
            Conf.Begin("frame");
            Conf.Add("f", Frame);
            Conf.Add("hp", m_dummy.Hp);
            Conf.Add("invuln", Conf.B(m_dummy.Invulnerable));
            Conf.Add("hits", m_dummy.Hits);
            Conf.Add("blocked", m_dummy.Blocked);
            Conf.Add("dx", Conf.P(m_dummy.Body.position.x));
            Conf.Add("dvx", Conf.P(m_dummy.Body.linearVelocity.x));
            Conf.Add("active", Conf.B(m_hitbox.gameObject.activeSelf));
            Conf.Add("en", m_hitbox.Enables);
            Conf.Add("dis", m_hitbox.Disables);
            Conf.Add("can", m_cancelled);
            Conf.Add("exp", m_expired);
            Conf.Add("pose", Conf.P(m_pose.localPosition.x));
            Conf.End();
        }
    }
}
