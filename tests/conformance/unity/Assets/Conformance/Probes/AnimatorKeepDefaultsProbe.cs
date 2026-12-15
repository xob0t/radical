using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("animator-keep-defaults")]
    public class AnimatorKeepDefaultsProbe : Probe
    {
        public Animator actor;
        public GameObject target;
        public SpriteRenderer art;

        public override int Frames { get { return 10; } }

        protected override void Step()
        {
            if (Conf.Case == "brief-enable" || Conf.Case == "brief-keep")
            {
                switch (Frame)
                {
                    case 0:
                        actor.keepAnimatorStateOnDisable = Conf.Case == "brief-keep";
                        actor.writeDefaultValuesOnDisable = true;
                        break;
                    case 1:
                        actor.gameObject.SetActive(false);
                        break;
                    case 2:
                        actor.gameObject.SetActive(true);
                        actor.Play("Hide", 0, 0f);
                        actor.gameObject.SetActive(false);
                        break;
                    case 4:
                        actor.gameObject.SetActive(true);
                        break;
                    case 7:
                        Finish();
                        break;
                }
                return;
            }
            bool hierarchy = Conf.Case == "hierarchy" || Conf.Case == "hierarchy-edit";
            switch (Frame)
            {
                case 0:
                    actor.keepAnimatorStateOnDisable = true;
                    actor.Play("Hide", 0, 0f);
                    break;
                case 2:
                    if (hierarchy) actor.gameObject.SetActive(false);
                    else actor.enabled = false;
                    break;
                case 3:
                    if (Conf.Case == "edit" || Conf.Case == "hierarchy-edit")
                    {
                        target.transform.localPosition = new Vector3(9f, 0f, 0f);
                        art.color = new Color(1f, 1f, 1f, 0.75f);
                    }
                    if (Conf.Case == "structure") new GameObject("Extra").transform.SetParent(actor.transform, false);
                    break;
                case 4:
                    if (hierarchy) actor.gameObject.SetActive(true);
                    else actor.enabled = true;
                    actor.Play(Conf.Case == "hold" ? "Hold" : "Rest", 0, 0f);
                    break;
                case 6:
                    actor.Play("Hide", 0, 0f);
                    break;
                case 7:
                    actor.Play("Rest", 0, 0f);
                    break;
                case 8:
                    Finish();
                    break;
            }
        }

        void LateUpdate()
        {
            Conf.Begin("frame");
            Conf.Add("i", Frame);
            Conf.Add("active", Conf.B(target.activeSelf));
            Conf.Add("x", Conf.P(target.transform.localPosition.x));
            Conf.Add("enabled", Conf.B(art.enabled));
            Conf.Add("alpha", Conf.P(art.color.a));
            Conf.End();
        }
    }
}
