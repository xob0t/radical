using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-ignore-collision")]
    public class Physics3DIgnoreCollisionProbe : Probe
    {
        SphereCollider dynA, dynB;
        Rigidbody rbA, rbB;
        Collision3DLog logA, logB;

        BoxCollider floorCol, dropCol;
        Rigidbody dropRb;
        Collision3DLog dropLog;

        BoxCollider sleepFloorCol, sleepDropCol;
        Rigidbody sleepDropRb;
        Collision3DLog sleepDropLog;

        BoxCollider trigCol, visCol;
        Rigidbody visRb;
        Trigger3DLog trigLog;

        BoxCollider poolA, poolB;
        Rigidbody poolRb;
        Collision3DLog poolLog;

        CharacterController cc1, cc2;
        BoxCollider ccWall;

        int step;
        public override int Frames { get { return 120; } }

        void Awake()
        {
            Physics.gravity = new Vector3(0f, -10f, 0f);

            // 1. Coincident dynamic spheres ignored before any FixedUpdate or SyncTransforms.
            var goA = new GameObject("DynA");
            goA.transform.position = new Vector3(0f, 0f, 0f);
            dynA = goA.AddComponent<SphereCollider>();
            rbA = goA.AddComponent<Rigidbody>();
            rbA.useGravity = false;
            logA = goA.AddComponent<Collision3DLog>();

            var goB = new GameObject("DynB");
            goB.transform.position = new Vector3(0f, 0f, 0f);
            dynB = goB.AddComponent<SphereCollider>();
            rbB = goB.AddComponent<Rigidbody>();
            rbB.useGravity = false;
            logB = goB.AddComponent<Collision3DLog>();

            Conf.Line("init before=" + Conf.B(Physics.GetIgnoreCollision(dynA, dynB)) +
                      " rev=" + Conf.B(Physics.GetIgnoreCollision(dynB, dynA)));
            Physics.IgnoreCollision(dynA, dynB, true);
            Physics.IgnoreCollision(dynA, dynA, true);
            Conf.Line("init after=" + Conf.B(Physics.GetIgnoreCollision(dynA, dynB)) +
                      " rev=" + Conf.B(Physics.GetIgnoreCollision(dynB, dynA)) +
                      " self=" + Conf.B(Physics.GetIgnoreCollision(dynA, dynA)));

            // 2. Dynamic box resting on static floor (awake ignore mid-contact).
            var floorGo = new GameObject("Floor");
            floorGo.transform.position = new Vector3(20f, 0f, 0f);
            floorCol = floorGo.AddComponent<BoxCollider>();
            floorCol.size = new Vector3(10f, 1f, 10f);

            var dropGo = new GameObject("Drop");
            dropGo.transform.position = new Vector3(20f, 1.0f, 0f);
            dropCol = dropGo.AddComponent<BoxCollider>();
            dropRb = dropGo.AddComponent<Rigidbody>();
            dropLog = dropGo.AddComponent<Collision3DLog>();

            // 3. Dynamic box resting on static floor until asleep, then ignored.
            var sFloorGo = new GameObject("SleepFloor");
            sFloorGo.transform.position = new Vector3(40f, 0f, 0f);
            sleepFloorCol = sFloorGo.AddComponent<BoxCollider>();
            sleepFloorCol.size = new Vector3(10f, 1f, 10f);

            var sDropGo = new GameObject("SleepDrop");
            sDropGo.transform.position = new Vector3(40f, 1.0f, 0f);
            sleepDropCol = sDropGo.AddComponent<BoxCollider>();
            sleepDropRb = sDropGo.AddComponent<Rigidbody>();
            sleepDropLog = sDropGo.AddComponent<Collision3DLog>();

            // 4. Trigger vs dynamic solid.
            var trigGo = new GameObject("Trig");
            trigGo.transform.position = new Vector3(60f, 0f, 0f);
            trigCol = trigGo.AddComponent<BoxCollider>();
            trigCol.isTrigger = true;
            trigLog = trigGo.AddComponent<Trigger3DLog>();

            var visGo = new GameObject("Vis");
            visGo.transform.position = new Vector3(60f, 0f, 0f);
            visCol = visGo.AddComponent<BoxCollider>();
            visRb = visGo.AddComponent<Rigidbody>();
            visRb.useGravity = false;
            Physics.IgnoreCollision(trigCol, visCol, true);

            // 5. Lifecycle pair (disable/re-enable across steps, deactivate/reactivate across steps, rebuild).
            var poolAGo = new GameObject("PoolA");
            poolAGo.transform.position = new Vector3(80f, 0f, 0f);
            poolA = poolAGo.AddComponent<BoxCollider>();

            var poolBGo = new GameObject("PoolB");
            poolBGo.transform.position = new Vector3(80f, 5f, 0f);
            poolB = poolBGo.AddComponent<BoxCollider>();
            poolRb = poolBGo.AddComponent<Rigidbody>();
            poolRb.useGravity = false;
            poolLog = poolBGo.AddComponent<Collision3DLog>();

            // 6. CharacterController vs static wall and vs CharacterController.
            var cc1Go = new GameObject("CC1");
            cc1Go.transform.position = new Vector3(100f, 0f, 0f);
            cc1 = cc1Go.AddComponent<CharacterController>();

            var wallGo = new GameObject("CCWall");
            wallGo.transform.position = new Vector3(102f, 0f, 0f);
            ccWall = wallGo.AddComponent<BoxCollider>();
            ccWall.size = new Vector3(1f, 4f, 4f);

            var cc2Go = new GameObject("CC2");
            cc2Go.transform.position = new Vector3(100f, 0f, 2f);
            cc2 = cc2Go.AddComponent<CharacterController>();
        }

        void FixedUpdate()
        {
            step++;
            if (step == 2)
            {
                // Coincident spheres stayed overlapped with no events.
                Conf.Line("dyn_ignored dist=" + Conf.B(Vector3.Distance(dynA.transform.position, dynB.transform.position) < 0.01f) +
                          " evA=" + logA.events + " evB=" + logB.events +
                          " get=" + Conf.B(Physics.GetIgnoreCollision(dynA, dynB)));
                logA.events = logB.events = "";

                // Re-enable collision mid-overlap!
                Physics.IgnoreCollision(dynA, dynB, false);
                Conf.Line("dyn_reenabled get=" + Conf.B(Physics.GetIgnoreCollision(dynA, dynB)));

                // Trigger was ignored.
                Conf.Line("trig_ignored ev=" + trigLog.events + " get=" + Conf.B(Physics.GetIgnoreCollision(trigCol, visCol)));
                trigLog.events = "";
                Physics.IgnoreCollision(trigCol, visCol, false);

                // Awake drop is touching floor; ignore mid-contact.
                Conf.Line("drop_before ev=" + dropLog.events + " y=" + Conf.B(dropRb.position.y > 0.9f));
                dropLog.events = "";
                Physics.IgnoreCollision(floorCol, dropCol, true);
            }
            else if (step == 4)
            {
                Conf.Line("dyn_after_reenable sep=" + Conf.B(Vector3.Distance(dynA.transform.position, dynB.transform.position) > 0.05f) +
                          " evA=" + logA.events);
                logA.events = logB.events = "";

                Conf.Line("trig_reenabled ev=" + trigLog.events);
                trigLog.events = "";
                Physics.IgnoreCollision(trigCol, visCol, true);
            }
            else if (step == 6)
            {
                Conf.Line("trig_reignored ev=" + trigLog.events);
                trigLog.events = "";

                // Disable across a FixedUpdate step.
                Physics.IgnoreCollision(poolA, poolB, true);
                poolB.enabled = false;
                Conf.Line("pool_dis_imm get=" + Conf.B(Physics.GetIgnoreCollision(poolA, poolB)));
            }
            else if (step == 8)
            {
                Conf.Line("pool_dis_step get=" + Conf.B(Physics.GetIgnoreCollision(poolA, poolB)));
                poolB.transform.position = new Vector3(80f, 0.5f, 0f);
                poolB.enabled = true;
                poolLog.events = "";
                Conf.Line("pool_reen_imm get=" + Conf.B(Physics.GetIgnoreCollision(poolA, poolB)));
            }
            else if (step == 10)
            {
                Conf.Line("pool_reen_step get=" + Conf.B(Physics.GetIgnoreCollision(poolA, poolB)) +
                          " ev=" + poolLog.events +
                          " stayed=" + Conf.B(Mathf.Abs(poolRb.position.y - 0.5f) < 0.01f));
                poolLog.events = "";

                // Deactivate across a FixedUpdate step.
                poolB.gameObject.SetActive(false);
                Conf.Line("pool_deact_imm get=" + Conf.B(Physics.GetIgnoreCollision(poolA, poolB)));
            }
            else if (step == 12)
            {
                Conf.Line("drop_after_ignore ev=" + dropLog.events + " fell=" + Conf.B(dropRb.position.y < 0.85f));
                dropLog.events = "";

                Conf.Line("pool_deact_step get=" + Conf.B(Physics.GetIgnoreCollision(poolA, poolB)));
                poolB.gameObject.SetActive(true);
                poolLog.events = "";
                Conf.Line("pool_react_imm get=" + Conf.B(Physics.GetIgnoreCollision(poolA, poolB)));
            }
            else if (step == 14)
            {
                Conf.Line("pool_react_step get=" + Conf.B(Physics.GetIgnoreCollision(poolA, poolB)) +
                          " ev=" + poolLog.events +
                          " stayed=" + Conf.B(Mathf.Abs(poolRb.position.y - 0.5f) < 0.01f));
                poolLog.events = "";

                // IgnoreCollision called while disabled or inactive (starting from false).
                Physics.IgnoreCollision(poolA, poolB, false);
                poolB.enabled = false;
                Physics.IgnoreCollision(poolA, poolB, true);
                bool igWhileDis = Physics.GetIgnoreCollision(poolA, poolB);
                poolB.enabled = true;
                bool igAfterDis = Physics.GetIgnoreCollision(poolA, poolB);
                Conf.Line("ignore_while_dis while=" + Conf.B(igWhileDis) + " after=" + Conf.B(igAfterDis));

                Physics.IgnoreCollision(poolA, poolB, false);
                poolB.gameObject.SetActive(false);
                Physics.IgnoreCollision(poolA, poolB, true);
                bool igWhileInact = Physics.GetIgnoreCollision(poolA, poolB);
                poolB.gameObject.SetActive(true);
                bool igAfterInact = Physics.GetIgnoreCollision(poolA, poolB);
                Conf.Line("ignore_while_inact while=" + Conf.B(igWhileInact) + " after=" + Conf.B(igAfterInact));

                // Actor rebuild (mass change) preserves IgnoreCollision.
                poolRb.mass = 5f;
                Physics.SyncTransforms();
                Conf.Line("mass_rebuild get=" + Conf.B(Physics.GetIgnoreCollision(poolA, poolB)));

                // CharacterController vs static wall and vs CharacterController.
                Physics.IgnoreCollision(cc1, ccWall, true);
                bool ccGet1 = Physics.GetIgnoreCollision(cc1, ccWall);
                cc1.Move(new Vector3(4f, 0f, 0f));
                bool passedWall = cc1.transform.position.x > 103.5f;
                cc1.enabled = false;
                cc1.transform.position = new Vector3(100f, 0f, 0f);
                cc1.enabled = true;
                bool ccAfterDis = Physics.GetIgnoreCollision(cc1, ccWall);
                Physics.IgnoreCollision(cc1, ccWall, false);
                bool ccAfterClear = Physics.GetIgnoreCollision(cc1, ccWall);
                cc1.Move(new Vector3(4f, 0f, 0f));
                bool blockedWall = cc1.transform.position.x < 101.5f;
                Conf.Line("cc_wall get=" + Conf.B(ccGet1) + " passed=" + Conf.B(passedWall) +
                          " afterDis=" + Conf.B(ccAfterDis) + " cleared=" + Conf.B(ccAfterClear) +
                          " blocked=" + Conf.B(blockedWall));

                cc1.enabled = false;
                cc1.transform.position = new Vector3(100f, 0f, 0f);
                cc1.enabled = true;
                Physics.IgnoreCollision(cc1, cc2, true);
                bool cc2Get = Physics.GetIgnoreCollision(cc1, cc2);
                cc1.Move(new Vector3(0f, 0f, 4f));
                bool passedCC2 = cc1.transform.position.z > 3.5f;
                Physics.IgnoreCollision(cc1, cc2, false);
                cc1.enabled = false;
                cc1.transform.position = new Vector3(100f, 0f, 0f);
                cc1.enabled = true;
                cc1.Move(new Vector3(0f, 0f, 4f));
                bool blockedCC2 = cc1.transform.position.z < 1.5f;
                Conf.Line("cc_cc get=" + Conf.B(cc2Get) + " passed=" + Conf.B(passedCC2) + " blocked=" + Conf.B(blockedCC2));
            }
            else if (step == 80)
            {
                Conf.Line("sleep_before sleeping=" + Conf.B(sleepDropRb.IsSleeping()) +
                          " y=" + Conf.B(sleepDropRb.position.y > 0.9f));
                sleepDropLog.events = "";
                Physics.IgnoreCollision(sleepFloorCol, sleepDropCol, true);
                Conf.Line("sleep_ignore_imm sleeping=" + Conf.B(sleepDropRb.IsSleeping()));
            }
            else if (step == 100)
            {
                Conf.Line("sleep_after sleeping=" + Conf.B(sleepDropRb.IsSleeping()) +
                          " fell=" + Conf.B(sleepDropRb.position.y < 0.5f) +
                          " ev=" + sleepDropLog.events);
                Finish();
            }
        }

        protected override void Step() { }
    }
}
