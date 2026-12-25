using UnityEngine;

namespace RadicalConformance
{
    public class CoreMessageBase : MonoBehaviour
    {
        public string tagName = "";

        void BaseOnly()
        {
            Conf.Line("MSG " + tagName + ".BaseOnly");
        }

        protected void BaseOverridden()
        {
            Conf.Line("MSG " + tagName + ".BaseOverridden(base)");
        }

        void BaseArg(int v)
        {
            Conf.Line("MSG " + tagName + ".BaseArg=" + v);
        }

        void BaseNoArg()
        {
            Conf.Line("MSG " + tagName + ".BaseNoArg");
        }
    }
}
