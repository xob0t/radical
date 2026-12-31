using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    public class CombatDummy : MonoBehaviour
    {
        public Rigidbody2D Body;
        public int Hp = 100;
        public bool Invulnerable;
        public int Hits;
        public int Blocked;
        Coroutine m_iframe;

        public void TryHit(int window, float knockbackX)
        {
            if (Invulnerable)
            {
                Blocked++;
                Conf.Line("blocked window=" + window + " hp=" + Hp);
                return;
            }
            Hp -= 10 * window;
            Hits++;
            Body.linearVelocity = new Vector2(knockbackX, 0f);
            Conf.Line("hit window=" + window + " hp=" + Hp + " vx=" + Conf.P(Body.linearVelocity.x));
            if (m_iframe != null) StopCoroutine(m_iframe);
            m_iframe = StartCoroutine(IframeTimer(0.16f));
        }

        IEnumerator IframeTimer(float seconds)
        {
            Invulnerable = true;
            yield return new WaitForSeconds(seconds);
            Invulnerable = false;
            m_iframe = null;
            Conf.Line("iframe_end hp=" + Hp);
        }
    }
}
