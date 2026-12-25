using UnityEngine;

namespace RadicalConformance
{
    public class CoreMessageReceiver : CoreMessageBase, ICoreMarker
    {
        public string MarkerLabel { get { return tagName; } }

        void PrivNoArg()
        {
            Conf.Line("MSG " + tagName + ".PrivNoArg");
        }

        public void PubNoArg()
        {
            Conf.Line("MSG " + tagName + ".PubNoArg");
        }

        void PrivInt(int v)
        {
            Conf.Line("MSG " + tagName + ".PrivInt=" + v);
        }

        public void PubString(string s)
        {
            Conf.Line("MSG " + tagName + ".PubString=" + (s ?? "<null>"));
        }

        public void PubObj(object o)
        {
            Conf.Line("MSG " + tagName + ".PubObj=" + (o != null ? o.ToString() : "<null>"));
        }

        public void Overload()
        {
            Conf.Line("MSG " + tagName + ".Overload()");
        }

        public void Overload(int v)
        {
            Conf.Line("MSG " + tagName + ".Overload(" + v + ")");
        }

        new void BaseOverridden()
        {
            Conf.Line("MSG " + tagName + ".BaseOverridden(derived)");
        }
    }
}
