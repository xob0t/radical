using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-controller-hierarchy")]
    public class Controller3DHierarchyProbe : Probe
    {
        CharacterController ccSame;
        CharacterController ccChildStatic;
        CharacterController ccChildKin;
        CharacterController ccChildDynOverlap;
        CharacterController ccChildDynAhead;
        CharacterController ccChildCc;
        CharacterController ccParentStatic;
        CharacterController ccReparent;
        Transform reparentWall;
        CharacterController ccChildTrig;
        Trigger3DLog trigLog;

        public override int Frames { get { return 4; } }

        static string FlagsStr(CollisionFlags f)
        {
            return ((int)f).ToString();
        }

        static string PosStr(Vector3 p, Vector3 origin)
        {
            var d = p - origin;
            return Conf.P(d.x) + " " + Conf.P(d.y) + " " + Conf.P(d.z);
        }

        void Awake()
        {
            Physics.gravity = Vector3.zero;

            // 1. Same GameObject solid BoxCollider.
            var sameGo = new GameObject("SameGo");
            sameGo.transform.position = new Vector3(0f, 0f, 0f);
            ccSame = sameGo.AddComponent<CharacterController>();
            var sameBox = sameGo.AddComponent<BoxCollider>();
            sameBox.size = Vector3.one;

            // 2. Child static solid BoxCollider at local origin.
            var csGo = new GameObject("ChildStaticRoot");
            csGo.transform.position = new Vector3(20f, 0f, 0f);
            ccChildStatic = csGo.AddComponent<CharacterController>();
            var csChild = new GameObject("ChildStaticBox");
            csChild.transform.SetParent(csGo.transform, false);
            var csBox = csChild.AddComponent<BoxCollider>();
            csBox.size = Vector3.one;

            // 3. Scaled CharacterController + child kinematic BoxCollider at local origin.
            var ckGo = new GameObject("ChildKinRoot");
            ckGo.transform.position = new Vector3(40f, 0f, 0f);
            ckGo.transform.localScale = new Vector3(5f, 5f, 5f);
            ccChildKin = ckGo.AddComponent<CharacterController>();
            ccChildKin.radius = 0.2f;
            ccChildKin.height = 1.6f;
            ccChildKin.skinWidth = 0.1f;
            var ckChild = new GameObject("ChildKinBox");
            ckChild.transform.SetParent(ckGo.transform, false);
            var ckBox = ckChild.AddComponent<BoxCollider>();
            ckBox.size = new Vector3(0.2f, 0.2f, 0.2f);
            var ckRb = ckChild.AddComponent<Rigidbody>();
            ckRb.isKinematic = true;
            ckRb.useGravity = false;

            // 4. Child dynamic Rigidbody + BoxCollider overlapping at local origin.
            var cdoGo = new GameObject("ChildDynOverlapRoot");
            cdoGo.transform.position = new Vector3(60f, 0f, 0f);
            ccChildDynOverlap = cdoGo.AddComponent<CharacterController>();
            var cdoChild = new GameObject("ChildDynOverlapBox");
            cdoChild.transform.SetParent(cdoGo.transform, false);
            cdoChild.AddComponent<BoxCollider>().size = Vector3.one;
            var cdoRb = cdoChild.AddComponent<Rigidbody>();
            cdoRb.isKinematic = false;
            cdoRb.useGravity = false;

            // 5. Child dynamic Rigidbody + BoxCollider placed ahead of the controller.
            var cdaGo = new GameObject("ChildDynAheadRoot");
            cdaGo.transform.position = new Vector3(80f, 0f, 0f);
            ccChildDynAhead = cdaGo.AddComponent<CharacterController>();
            var cdaChild = new GameObject("ChildDynAheadBox");
            cdaChild.transform.SetParent(cdaGo.transform, false);
            cdaChild.transform.localPosition = new Vector3(1.2f, 0f, 0f);
            cdaChild.AddComponent<BoxCollider>().size = Vector3.one;
            var cdaRb = cdaChild.AddComponent<Rigidbody>();
            cdaRb.isKinematic = false;
            cdaRb.useGravity = false;

            // 6. Child CharacterController placed ahead of the controller.
            var cccGo = new GameObject("ChildCcRoot");
            cccGo.transform.position = new Vector3(100f, 0f, 0f);
            ccChildCc = cccGo.AddComponent<CharacterController>();
            var cccChild = new GameObject("ChildCcSub");
            cccChild.transform.SetParent(cccGo.transform, false);
            cccChild.transform.localPosition = new Vector3(1.5f, 0f, 0f);
            cccChild.AddComponent<CharacterController>();

            // 7. Parent static platform + child CharacterController above it.
            var parGo = new GameObject("ParentPlatform");
            parGo.transform.position = new Vector3(120f, 0f, 0f);
            parGo.AddComponent<BoxCollider>().size = new Vector3(4f, 1f, 4f);
            var parChild = new GameObject("ParentChildCc");
            parChild.transform.SetParent(parGo.transform, false);
            parChild.transform.localPosition = new Vector3(0f, 1.8f, 0f);
            ccParentStatic = parChild.AddComponent<CharacterController>();

            // 8. Static wall reparented into and out of the SAME unbroken controller's subtree
            //    while preserving world pose (exercises static-geometry cache invalidation).
            var repGo = new GameObject("ReparentCc");
            repGo.transform.position = new Vector3(140f, 0f, 0f);
            ccReparent = repGo.AddComponent<CharacterController>();
            var wallGo = new GameObject("ReparentWall");
            wallGo.transform.position = new Vector3(141.35f, 0f, 0f);
            wallGo.AddComponent<BoxCollider>().size = new Vector3(1f, 4f, 4f);
            reparentWall = wallGo.transform;

            // 9. Child trigger BoxCollider + kinematic Rigidbody sweeping into an external static collider.
            var trigRoot = new GameObject("ChildTrigRoot");
            trigRoot.transform.position = new Vector3(160f, 0f, 0f);
            ccChildTrig = trigRoot.AddComponent<CharacterController>();
            var trigChild = new GameObject("ChildTrigBox");
            trigChild.transform.SetParent(trigRoot.transform, false);
            var trigCol = trigChild.AddComponent<BoxCollider>();
            trigCol.size = new Vector3(1.2f, 1.2f, 1.2f);
            trigCol.isTrigger = true;
            var trigRb = trigChild.AddComponent<Rigidbody>();
            trigRb.isKinematic = true;
            trigRb.useGravity = false;
            trigLog = trigChild.AddComponent<Trigger3DLog>();
            var extWall = new GameObject("ExtStaticBox");
            extWall.transform.position = new Vector3(161.8f, 0f, 0f);
            extWall.AddComponent<BoxCollider>().size = new Vector3(1f, 4f, 4f);
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                Physics.SyncTransforms();

                var fSame = ccSame.Move(new Vector3(0.5f, 0f, 0f));
                Conf.Line("same " + FlagsStr(fSame) + " " + PosStr(ccSame.transform.position, new Vector3(0f, 0f, 0f)));

                var fCs = ccChildStatic.Move(new Vector3(0.5f, 0f, 0f));
                Conf.Line("child_static " + FlagsStr(fCs) + " " + PosStr(ccChildStatic.transform.position, new Vector3(20f, 0f, 0f)));

                var fCk = ccChildKin.Move(new Vector3(0.5f, 0f, 0f));
                Conf.Line("child_kin0 " + FlagsStr(fCk) + " " + PosStr(ccChildKin.transform.position, new Vector3(40f, 0f, 0f)));

                var fCdo = ccChildDynOverlap.Move(new Vector3(0.5f, 0f, 0f));
                Conf.Line("child_dyn_overlap " + FlagsStr(fCdo) + " " + PosStr(ccChildDynOverlap.transform.position, new Vector3(60f, 0f, 0f)));

                var fCda = ccChildDynAhead.Move(new Vector3(1.0f, 0f, 0f));
                Conf.Line("child_dyn_ahead " + FlagsStr(fCda) + " " + PosStr(ccChildDynAhead.transform.position, new Vector3(80f, 0f, 0f)));

                var fCcc = ccChildCc.Move(new Vector3(1.0f, 0f, 0f));
                Conf.Line("child_cc_ahead " + FlagsStr(fCcc) + " " + PosStr(ccChildCc.transform.position, new Vector3(100f, 0f, 0f)));

                var fPar = ccParentStatic.Move(new Vector3(0f, -1.0f, 0f));
                Conf.Line("parent_static " + FlagsStr(fPar) + " " + PosStr(ccParentStatic.transform.position, new Vector3(120f, 0f, 0f)));

                var fRep0 = ccReparent.Move(new Vector3(0.5f, 0f, 0f));
                Conf.Line("reparent_before " + FlagsStr(fRep0) + " " + PosStr(ccReparent.transform.position, new Vector3(140f, 0f, 0f)));

                // Move child trigger closer to external static collider (still outside controller collision).
                ccChildTrig.Move(new Vector3(0.8f, 0f, 0f));
                return;
            }

            if (Frame == 1)
            {
                var fCk1 = ccChildKin.Move(new Vector3(0.5f, 0f, 0f));
                Conf.Line("child_kin1 " + FlagsStr(fCk1) + " " + PosStr(ccChildKin.transform.position, new Vector3(40f, 0f, 0f)));

                // Reparent static wall underneath the SAME unbroken CC without changing wall's world pose.
                reparentWall.SetParent(ccReparent.transform, true);
                Physics.SyncTransforms();

                var fRep1 = ccReparent.Move(new Vector3(0.5f, 0f, 0f));
                Conf.Line("reparent_child " + FlagsStr(fRep1) + " " + PosStr(ccReparent.transform.position, new Vector3(140f, 0f, 0f)));
                return;
            }

            if (Frame == 2)
            {
                // Detach static wall back to world root keeping its world pose unchanged on the SAME unbroken CC,
                // step back slightly, then advance into the now-external static wall.
                reparentWall.SetParent(null, true);
                Physics.SyncTransforms();
                ccReparent.Move(new Vector3(-0.2f, 0f, 0f));

                var fRep2 = ccReparent.Move(new Vector3(0.5f, 0f, 0f));
                Conf.Line("reparent_detached " + FlagsStr(fRep2) + " " + PosStr(ccReparent.transform.position, new Vector3(140f, 0f, 0f)));
                return;
            }

            if (Frame == 3)
            {
                var tokens = trigLog.events.Trim().Split(new char[] { ' ' }, System.StringSplitOptions.RemoveEmptyEntries);
                System.Array.Sort(tokens, System.StringComparer.Ordinal);
                Conf.Line("child_trig " + string.Join(" ", tokens));
                Finish();
            }
        }
    }
}
