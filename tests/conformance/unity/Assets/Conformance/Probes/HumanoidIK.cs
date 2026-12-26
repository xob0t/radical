using UnityEngine;

namespace RadicalConformance
{
    public class HumanoidIK : MonoBehaviour
    {
        public Animator actor;
        public bool record;

        void OnAnimatorIK(int layer)
        {
            if (!record) return;
            const AvatarIKGoal goal = AvatarIKGoal.LeftHand;
            actor.SetIKPositionWeight(goal, .75f);
            actor.SetIKRotationWeight(goal, .5f);
            actor.SetIKPosition(goal, new Vector3(-.25f, 1.25f, .375f));
            actor.SetIKRotation(goal, Quaternion.identity);
            actor.SetLookAtPosition(new Vector3(1, 2, 3));
            actor.SetLookAtWeight(.5f);
            Conf.Begin("ik");
            Conf.Add("layer", layer);
            Conf.Add("positionWeight", Conf.F(actor.GetIKPositionWeight(goal)));
            Conf.Add("rotationWeight", Conf.F(actor.GetIKRotationWeight(goal)));
            Conf.Add("position", Conf.V(actor.GetIKPosition(goal)));
            Conf.Add("rotation", Conf.Q(actor.GetIKRotation(goal)));
            Conf.End();
        }
    }
}
