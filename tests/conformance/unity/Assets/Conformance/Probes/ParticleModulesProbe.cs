using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("particle-modules")]
    public class ParticleModulesProbe : Probe
    {
        static ParticleSystem MakeClean(string name)
        {
            var go = new GameObject(name);
            go.SetActive(false);
            var ps = go.AddComponent<ParticleSystem>();
            var main = ps.main;
            main.playOnAwake = false;
            main.duration = 5f;
            main.loop = true;
            main.startLifetime = 2f;
            main.startSpeed = 0f;
            main.startSize = 1f;
            main.startRotation = 0f;
            main.gravityModifier = 0f;
            main.maxParticles = 100;
            main.simulationSpace = ParticleSystemSimulationSpace.Local;
            main.scalingMode = ParticleSystemScalingMode.Local;
            main.simulationSpeed = 1f;
            var emission = ps.emission;
            emission.enabled = true;
            emission.rateOverTime = 0f;
            emission.rateOverDistance = 0f;
            emission.burstCount = 0;
            var shape = ps.shape;
            shape.enabled = false;
            ps.useAutoRandomSeed = false;
            ps.randomSeed = 12345u;
            go.SetActive(true);
            return ps;
        }

        static void LogPV(string tag, ParticleSystem.Particle p)
        {
            Conf.Begin(tag);
            Conf.Add("pos", Conf.V(p.position));
            Conf.Add("vel", Conf.V(p.velocity));
            Conf.Add("avel", Conf.V(p.animatedVelocity));
            Conf.Add("tvel", Conf.V(p.totalVelocity));
            Conf.End();
        }

        void RunSpaceAndScalingTests()
        {
            // Simulation spaces: Local, World, Custom (with translated, rotated, scaled custom space).
            var customGo = new GameObject("CustomSpace");
            customGo.transform.position = new Vector3(10f, 20f, 30f);
            customGo.transform.eulerAngles = new Vector3(0f, 0f, 90f);
            customGo.transform.localScale = new Vector3(2f, 3f, 4f);

            var spaces = new[]
            {
                ParticleSystemSimulationSpace.Local,
                ParticleSystemSimulationSpace.World,
                ParticleSystemSimulationSpace.Custom
            };
            var spaceNames = new[] { "local", "world", "custom" };
            for (int i = 0; i < spaces.Length; i++)
            {
                var ps = MakeClean("Space_" + spaceNames[i]);
                ps.transform.position = new Vector3(1f, 2f, 3f);
                ps.transform.eulerAngles = new Vector3(0f, 0f, 90f);
                ps.transform.localScale = new Vector3(2f, 2f, 2f);
                var main = ps.main;
                main.simulationSpace = spaces[i];
                if (spaces[i] == ParticleSystemSimulationSpace.Custom)
                    main.customSimulationSpace = customGo.transform;
                main.scalingMode = ParticleSystemScalingMode.Hierarchy;
                main.startSpeed = 4f;
                main.startSize = 2f;
                var sh = ps.shape;
                sh.enabled = true;
                sh.shapeType = ParticleSystemShapeType.Box;
                sh.scale = Vector3.zero;
                sh.position = new Vector3(1f, 0f, 0f);
                ps.Emit(1);
                var buf = new ParticleSystem.Particle[1];
                ps.GetParticles(buf);
                Conf.Begin("space-" + spaceNames[i] + "-emit");
                Conf.Add("pos", Conf.V(buf[0].position));
                Conf.Add("vel", Conf.V(buf[0].velocity));
                Conf.Add("sz", Conf.V(buf[0].startSize3D));
                Conf.Add("csz", Conf.F(buf[0].GetCurrentSize(ps)));
                Conf.End();

                ps.transform.position = new Vector3(5f, 6f, 7f);
                ps.Simulate(0.25f, false, false, false);
                ps.GetParticles(buf);
                Conf.Begin("space-" + spaceNames[i] + "-step");
                Conf.Add("pos", Conf.V(buf[0].position));
                Conf.Add("vel", Conf.V(buf[0].velocity));
                Conf.End();
                Destroy(ps.gameObject);
            }
            Destroy(customGo);

            // ScalingMode: Hierarchy, Local, Shape in Local vs World space on a scaled parent + child.
            var parent = new GameObject("ScaleParent");
            parent.transform.localScale = new Vector3(2f, 3f, 4f);
            var modes = new[]
            {
                ParticleSystemScalingMode.Hierarchy,
                ParticleSystemScalingMode.Local,
                ParticleSystemScalingMode.Shape
            };
            var modeNames = new[] { "hier", "local", "shape" };
            var simSpaces = new[] { ParticleSystemSimulationSpace.Local, ParticleSystemSimulationSpace.World };
            var simNames = new[] { "loc", "wld" };
            for (int si = 0; si < simSpaces.Length; si++)
            {
                for (int mi = 0; mi < modes.Length; mi++)
                {
                    var ps = MakeClean("Scale_" + simNames[si] + "_" + modeNames[mi]);
                    ps.transform.SetParent(parent.transform, false);
                    ps.transform.localScale = new Vector3(1f, 2f, 1f);
                    var main = ps.main;
                    main.simulationSpace = simSpaces[si];
                    main.scalingMode = modes[mi];
                    main.startSpeed = 2f;
                    main.startSize = 3f;
                    var sh = ps.shape;
                    sh.enabled = true;
                    sh.shapeType = ParticleSystemShapeType.Box;
                    sh.scale = Vector3.zero;
                    sh.position = new Vector3(1f, 1f, 1f);
                    ps.Emit(1);
                    var buf = new ParticleSystem.Particle[1];
                    ps.GetParticles(buf);
                    Conf.Begin("scale-" + simNames[si] + "-" + modeNames[mi]);
                    Conf.Add("pos", Conf.V(buf[0].position));
                    Conf.Add("vel", Conf.V(buf[0].velocity));
                    Conf.Add("sz", Conf.V(buf[0].startSize3D));
                    Conf.Add("csz", Conf.F(buf[0].GetCurrentSize(ps)));
                    Conf.End();
                    Destroy(ps.gameObject);
                }
            }
            Destroy(parent);
        }

        void RunGravityTests()
        {
            // Basic gravity integration: 1 step and 5 steps.
            var ps = MakeClean("Grav");
            var m = ps.main;
            m.gravityModifier = 1f;
            ps.Emit(new ParticleSystem.EmitParams { velocity = new Vector3(0f, 5f, 0f) }, 1);
            ps.Simulate(0.1f, false, false, false);
            var buf = new ParticleSystem.Particle[1];
            ps.GetParticles(buf);
            LogPV("grav-1step", buf[0]);
            for (int i = 0; i < 4; i++) ps.Simulate(0.1f, false, false, false);
            ps.GetParticles(buf);
            LogPV("grav-5step", buf[0]);
            Destroy(ps.gameObject);

            // Gravity in rotated Local space.
            var psRot = MakeClean("GravRotLocal");
            psRot.transform.eulerAngles = new Vector3(0f, 0f, 90f);
            var mr = psRot.main;
            mr.simulationSpace = ParticleSystemSimulationSpace.Local;
            mr.gravityModifier = 1f;
            psRot.Emit(1);
            psRot.Simulate(0.1f, false, false, false);
            psRot.GetParticles(buf);
            LogPV("grav-rot-local", buf[0]);
            Destroy(psRot.gameObject);

            // Gravity in rotated Custom space.
            var custom = new GameObject("GravCustom");
            custom.transform.eulerAngles = new Vector3(0f, 0f, 90f);
            var psCust = MakeClean("GravRotCustom");
            var mc = psCust.main;
            mc.simulationSpace = ParticleSystemSimulationSpace.Custom;
            mc.customSimulationSpace = custom.transform;
            mc.gravityModifier = 2f;
            psCust.Emit(1);
            psCust.Simulate(0.1f, false, false, false);
            psCust.GetParticles(buf);
            LogPV("grav-rot-custom", buf[0]);
            Destroy(psCust.gameObject);
            Destroy(custom);
        }

        void RunVelocityOverLifetimeTests()
        {
            var buf = new ParticleSystem.Particle[1];

            // Linear Local vs World space on rotated + scaled emitter in Local and World sim space.
            var simSpaces = new[] { ParticleSystemSimulationSpace.Local, ParticleSystemSimulationSpace.World };
            var simNames = new[] { "simLoc", "simWld" };
            var velSpaces = new[] { ParticleSystemSimulationSpace.Local, ParticleSystemSimulationSpace.World };
            var velNames = new[] { "vLoc", "vWld" };
            for (int si = 0; si < 2; si++)
            {
                for (int vi = 0; vi < 2; vi++)
                {
                    var ps = MakeClean("VolLin_" + si + "_" + vi);
                    ps.transform.eulerAngles = new Vector3(0f, 0f, 90f);
                    ps.transform.localScale = new Vector3(2f, 2f, 2f);
                    var m = ps.main;
                    m.simulationSpace = simSpaces[si];
                    m.scalingMode = ParticleSystemScalingMode.Hierarchy;
                    var vol = ps.velocityOverLifetime;
                    vol.enabled = true;
                    vol.space = velSpaces[vi];
                    vol.x = 2f;
                    vol.y = 3f;
                    vol.z = 4f;
                    ps.Emit(new ParticleSystem.EmitParams { position = Vector3.zero, velocity = Vector3.zero }, 1);
                    ps.Simulate(0.25f, false, false, false);
                    ps.GetParticles(buf);
                    LogPV("vol-" + simNames[si] + "-" + velNames[vi], buf[0]);
                    Destroy(ps.gameObject);
                }
            }

            // Radial with offset.
            var psRad = MakeClean("VolRad");
            var volR = psRad.velocityOverLifetime;
            volR.enabled = true;
            volR.radial = 3f;
            volR.orbitalOffsetX = 1f;
            psRad.Emit(new ParticleSystem.EmitParams { position = new Vector3(4f, 0f, 0f), velocity = Vector3.zero }, 1);
            psRad.Simulate(0.1f, false, false, false);
            psRad.GetParticles(buf);
            LogPV("vol-radial", buf[0]);
            Destroy(psRad.gameObject);

            // speedModifier with both initial velocity and linear VelocityOverLifetime.
            var psSpd = MakeClean("VolSpdMod");
            var volS = psSpd.velocityOverLifetime;
            volS.enabled = true;
            volS.x = 2f;
            volS.speedModifier = 0.5f;
            psSpd.Emit(new ParticleSystem.EmitParams { position = Vector3.zero, velocity = new Vector3(4f, 0f, 0f) }, 1);
            psSpd.Simulate(0.25f, false, false, false);
            psSpd.GetParticles(buf);
            LogPV("vol-spdmod", buf[0]);
            Destroy(psSpd.gameObject);
        }

        void RunLimitVelocityTests()
        {
            var buf = new ParticleSystem.Particle[1];

            // Magnitude limit, dampen = 1 and dampen = 0.5 at dt = 0.1 and dt = 0.02.
            var dampens = new[] { 1f, 0.5f };
            var dts = new[] { 0.1f, 0.02f };
            for (int di = 0; di < dampens.Length; di++)
            {
                for (int ti = 0; ti < dts.Length; ti++)
                {
                    var ps = MakeClean("LimMag_" + di + "_" + ti);
                    var lv = ps.limitVelocityOverLifetime;
                    lv.enabled = true;
                    lv.separateAxes = false;
                    lv.limit = 2f;
                    lv.dampen = dampens[di];
                    ps.Emit(new ParticleSystem.EmitParams { velocity = new Vector3(10f, 0f, 0f) }, 1);
                    ps.Simulate(dts[ti], false, false, false);
                    ps.GetParticles(buf);
                    LogPV("lim-mag-d" + di + "-t" + ti, buf[0]);
                    Destroy(ps.gameObject);
                }
            }

            // Separate axes in Local vs World space with rotated emitter.
            var spaces = new[] { ParticleSystemSimulationSpace.Local, ParticleSystemSimulationSpace.World };
            var sNames = new[] { "loc", "wld" };
            for (int si = 0; si < 2; si++)
            {
                var ps = MakeClean("LimSep_" + sNames[si]);
                ps.transform.eulerAngles = new Vector3(0f, 0f, 90f);
                var m = ps.main;
                m.simulationSpace = ParticleSystemSimulationSpace.World;
                var lv = ps.limitVelocityOverLifetime;
                lv.enabled = true;
                lv.separateAxes = true;
                lv.space = spaces[si];
                lv.limitX = 2f;
                lv.limitY = 4f;
                lv.limitZ = 6f;
                lv.dampen = 1f;
                ps.Emit(new ParticleSystem.EmitParams { velocity = new Vector3(10f, -10f, 10f) }, 1);
                ps.Simulate(0.1f, false, false, false);
                ps.GetParticles(buf);
                LogPV("lim-sep-" + sNames[si], buf[0]);
                Destroy(ps.gameObject);
            }

            // Drag combinations: multiplyDragByParticleSize x multiplyDragByParticleVelocity.
            for (int bySize = 0; bySize < 2; bySize++)
            {
                for (int byVel = 0; byVel < 2; byVel++)
                {
                    var ps = MakeClean("LimDrag_" + bySize + "_" + byVel);
                    var lv = ps.limitVelocityOverLifetime;
                    lv.enabled = true;
                    lv.limit = 100f;
                    lv.dampen = 0f;
                    lv.drag = 1f;
                    lv.multiplyDragByParticleSize = bySize == 1;
                    lv.multiplyDragByParticleVelocity = byVel == 1;
                    ps.Emit(new ParticleSystem.EmitParams { velocity = new Vector3(4f, 0f, 0f), startSize = 2f }, 1);
                    ps.Simulate(0.1f, false, false, false);
                    ps.GetParticles(buf);
                    LogPV("lim-drag-s" + bySize + "-v" + byVel, buf[0]);
                    Destroy(ps.gameObject);
                }
            }
        }

        void RunForceSizeRotColorTests()
        {
            var buf = new ParticleSystem.Particle[1];

            // ForceOverLifetime: Local vs World space on rotated emitter.
            var spaces = new[] { ParticleSystemSimulationSpace.Local, ParticleSystemSimulationSpace.World };
            var sNames = new[] { "loc", "wld" };
            for (int si = 0; si < 2; si++)
            {
                var ps = MakeClean("Force_" + sNames[si]);
                ps.transform.eulerAngles = new Vector3(0f, 0f, 90f);
                var m = ps.main;
                m.simulationSpace = ParticleSystemSimulationSpace.World;
                var f = ps.forceOverLifetime;
                f.enabled = true;
                f.space = spaces[si];
                f.x = 2f;
                f.y = 4f;
                f.z = 6f;
                ps.Emit(1);
                ps.Simulate(0.1f, false, false, false);
                ps.Simulate(0.1f, false, false, false);
                ps.GetParticles(buf);
                LogPV("force-" + sNames[si], buf[0]);
                Destroy(ps.gameObject);
            }

            // ForceOverLifetime with linear AnimationCurve (0->1) * 10 over startLifetime = 1s.
            var psFC = MakeClean("ForceCurve");
            var mfc = psFC.main;
            mfc.startLifetime = 1f;
            var fc = psFC.forceOverLifetime;
            fc.enabled = true;
            var linCurve = AnimationCurve.Linear(0f, 0f, 1f, 1f);
            var zeroCurve = AnimationCurve.Linear(0f, 0f, 1f, 0f);
            fc.x = new ParticleSystem.MinMaxCurve(10f, linCurve);
            fc.y = new ParticleSystem.MinMaxCurve(0f, zeroCurve);
            fc.z = new ParticleSystem.MinMaxCurve(0f, zeroCurve);
            psFC.Emit(1);
            psFC.Simulate(0.25f, false, false, false);
            psFC.GetParticles(buf);
            LogPV("force-curve-1", buf[0]);
            psFC.Simulate(0.25f, false, false, false);
            psFC.GetParticles(buf);
            LogPV("force-curve-2", buf[0]);
            Destroy(psFC.gameObject);

            // SizeOverLifetime: uniform curve and separateAxes.
            var psSz = MakeClean("SizeOverLife");
            var msz = psSz.main;
            msz.startLifetime = 1f;
            msz.startSize = 2f;
            var sol = psSz.sizeOverLifetime;
            sol.enabled = true;
            sol.separateAxes = false;
            sol.size = new ParticleSystem.MinMaxCurve(1f, AnimationCurve.Linear(0f, 0.5f, 1f, 2.5f));
            psSz.Emit(1);
            psSz.GetParticles(buf);
            Conf.Begin("sol-uniform");
            Conf.Add("t0", Conf.F(buf[0].GetCurrentSize(psSz)));
            psSz.Simulate(0.25f, false, false, false);
            psSz.GetParticles(buf);
            Conf.Add("t025", Conf.F(buf[0].GetCurrentSize(psSz)));
            psSz.Simulate(0.25f, false, false, false);
            psSz.GetParticles(buf);
            Conf.Add("t050", Conf.F(buf[0].GetCurrentSize(psSz)));
            Conf.Add("t050_3d", Conf.V(buf[0].GetCurrentSize3D(psSz)));
            Conf.End();

            sol.separateAxes = true;
            sol.x = 2f;
            sol.y = 3f;
            sol.z = 4f;
            psSz.Clear(false);
            psSz.Emit(new ParticleSystem.EmitParams { startSize3D = new Vector3(1f, 2f, 3f), startLifetime = 1f }, 1);
            psSz.GetParticles(buf);
            Conf.Begin("sol-sep");
            Conf.Add("s", Conf.F(buf[0].GetCurrentSize(psSz)));
            Conf.Add("s3", Conf.V(buf[0].GetCurrentSize3D(psSz)));
            Conf.End();
            Destroy(psSz.gameObject);

            // RotationOverLifetime: uniform Z and separateAxes 3D.
            var psRot = MakeClean("RotOverLife");
            var rol = psRot.rotationOverLifetime;
            rol.enabled = true;
            rol.separateAxes = false;
            rol.z = Mathf.PI * 0.5f; // 90 deg/s
            psRot.Emit(new ParticleSystem.EmitParams { rotation = 0f, angularVelocity = 30f, startLifetime = 2f }, 1);
            psRot.Simulate(0.5f, false, false, false);
            psRot.GetParticles(buf);
            Conf.Begin("rol-z");
            Conf.Add("rot", Conf.F(buf[0].rotation));
            Conf.Add("rot3", Conf.V(buf[0].rotation3D));
            Conf.Add("ang", Conf.F(buf[0].angularVelocity));
            Conf.Add("ang3", Conf.V(buf[0].angularVelocity3D));
            Conf.End();

            rol.separateAxes = true;
            rol.x = 1f;
            rol.y = 2f;
            rol.z = 3f;
            psRot.Clear(false);
            psRot.Emit(new ParticleSystem.EmitParams { rotation3D = Vector3.zero, startLifetime = 2f }, 1);
            psRot.Simulate(0.25f, false, false, false);
            psRot.GetParticles(buf);
            Conf.Begin("rol-3d");
            Conf.Add("rot3", Conf.V(buf[0].rotation3D));
            Conf.End();
            Destroy(psRot.gameObject);

            // ColorOverLifetime: constant color and gradient.
            var psCol = MakeClean("ColOverLife");
            var mcol = psCol.main;
            mcol.startLifetime = 1f;
            var col = psCol.colorOverLifetime;
            col.enabled = true;
            col.color = new ParticleSystem.MinMaxGradient(new Color(0.5f, 0.25f, 1f, 0.5f));
            psCol.Emit(new ParticleSystem.EmitParams { startColor = new Color32(200, 100, 50, 255), startLifetime = 1f }, 1);
            psCol.GetParticles(buf);
            var cConst = buf[0].GetCurrentColor(psCol);
            Conf.Begin("col-const");
            Conf.Add("rgba", cConst.r + "," + cConst.g + "," + cConst.b + "," + cConst.a);
            Conf.End();

            var grad = new Gradient();
            grad.SetKeys(
                new[] { new GradientColorKey(Color.red, 0f), new GradientColorKey(Color.blue, 1f) },
                new[] { new GradientAlphaKey(1f, 0f), new GradientAlphaKey(0f, 1f) }
            );
            col.color = new ParticleSystem.MinMaxGradient(grad);
            psCol.Clear(false);
            psCol.Emit(new ParticleSystem.EmitParams { startColor = new Color32(255, 255, 255, 255), startLifetime = 1f }, 1);
            psCol.GetParticles(buf);
            var cg0 = buf[0].GetCurrentColor(psCol);
            psCol.Simulate(0.5f, false, false, false);
            psCol.GetParticles(buf);
            var cg5 = buf[0].GetCurrentColor(psCol);
            psCol.Simulate(0.25f, false, false, false);
            psCol.GetParticles(buf);
            var cg75 = buf[0].GetCurrentColor(psCol);
            Conf.Begin("col-grad");
            Conf.Add("t0", cg0.r + "," + cg0.g + "," + cg0.b + "," + cg0.a);
            Conf.Add("t05", cg5.r + "," + cg5.g + "," + cg5.b + "," + cg5.a);
            Conf.Add("t075", cg75.r + "," + cg75.g + "," + cg75.b + "," + cg75.a);
            Conf.End();
            Destroy(psCol.gameObject);

            // Random-blended SizeOverLifetime (TwoCurves) and ColorOverLifetime (RandomColor):
            // verify GetCurrentSize / GetCurrentColor agree with ParticleSystemRenderer.BakeMesh on the same particle.
            var camGo = new GameObject("ModulesCam");
            camGo.transform.position = new Vector3(0f, 0f, -10f);
            var cam = camGo.AddComponent<Camera>();
            cam.orthographic = true;
            cam.orthographicSize = 5f;
            cam.enabled = false;

            var psRand = MakeClean("RandModules");
            var mr = psRand.main;
            mr.startLifetime = 1f;
            mr.startSize = 2f;
            var rdr = psRand.GetComponent<ParticleSystemRenderer>();
            if (rdr == null) rdr = psRand.gameObject.AddComponent<ParticleSystemRenderer>();
            rdr.renderMode = ParticleSystemRenderMode.Billboard;
            rdr.alignment = ParticleSystemRenderSpace.View;
            rdr.minParticleSize = 0f;
            rdr.maxParticleSize = 100f;

            var sol2 = psRand.sizeOverLifetime;
            sol2.enabled = true;
            sol2.separateAxes = false;
            sol2.size = new ParticleSystem.MinMaxCurve(
                1f,
                AnimationCurve.Linear(0f, 0.5f, 1f, 1.5f),
                AnimationCurve.Linear(0f, 1.5f, 1f, 3.5f));
            var colRand = psRand.colorOverLifetime;
            colRand.enabled = true;
            var gradRB = new Gradient();
            gradRB.SetKeys(
                new[] { new GradientColorKey(Color.red, 0f), new GradientColorKey(Color.blue, 1f) },
                new[] { new GradientAlphaKey(1f, 0f), new GradientAlphaKey(1f, 1f) });
            var mmgRand = new ParticleSystem.MinMaxGradient(gradRB);
            mmgRand.mode = ParticleSystemGradientMode.RandomColor;
            colRand.color = mmgRand;

            psRand.Emit(new ParticleSystem.EmitParams
            {
                position = Vector3.zero,
                startSize = 2f,
                startColor = new Color32(255, 255, 255, 255),
                startLifetime = 1f,
                randomSeed = 98765u
            }, 1);
            psRand.Simulate(0.5f, false, false, false);
            psRand.GetParticles(buf);
            float curSz = buf[0].GetCurrentSize(psRand);
            float curSzRepeat = buf[0].GetCurrentSize(psRand);
            Vector3 curSz3 = buf[0].GetCurrentSize3D(psRand);
            Color32 curCol = buf[0].GetCurrentColor(psRand);
            Color32 curColRepeat = buf[0].GetCurrentColor(psRand);

            var baked = new Mesh();
            rdr.BakeMesh(baked, cam, ParticleSystemBakeMeshOptions.BakePosition | ParticleSystemBakeMeshOptions.BakeRotationAndScale);
            Vector3[] bv = baked.vertices;
            Color32[] bc = baked.colors32;
            float minX = float.MaxValue, maxX = float.MinValue;
            for (int i = 0; i < bv.Length; i++)
            {
                if (bv[i].x < minX) minX = bv[i].x;
                if (bv[i].x > maxX) maxX = bv[i].x;
            }
            float bakedW = bv.Length >= 4 ? (maxX - minX) : -1f;
            bool bakeColMatch = bc.Length >= 4 &&
                Mathf.Abs(bc[0].r - curCol.r) <= 1 &&
                Mathf.Abs(bc[0].g - curCol.g) <= 1 &&
                Mathf.Abs(bc[0].b - curCol.b) <= 1 &&
                Mathf.Abs(bc[0].a - curCol.a) <= 1;

            Conf.Begin("rand-size-color");
            // At t=0.5: minCurve=1.0 -> size 2.0, maxCurve=2.5 -> size 5.0.
            Conf.Add("szInRange", Conf.B(curSz >= 1.99f && curSz <= 5.01f));
            Conf.Add("szStable", Conf.B(curSz == curSzRepeat && curSz == curSz3.x && curSz == curSz3.y));
            Conf.Add("szMatchesBake", Conf.B(Mathf.Abs(bakedW - curSz) < 1e-3f));
            Conf.Add("colInRange", Conf.B(curCol.g == 0 && curCol.a == 255 && curCol.r + curCol.b >= 254 && curCol.r + curCol.b <= 256));
            Conf.Add("colStable", Conf.B(curCol.r == curColRepeat.r && curCol.g == curColRepeat.g && curCol.b == curColRepeat.b && curCol.a == curColRepeat.a));
            Conf.Add("colMatchesBake", Conf.B(bakeColMatch));
            Conf.End();
            Destroy(psRand.gameObject);
            Destroy(camGo);
        }

        void RunOrbitalTests()
        {
            var buf = new ParticleSystem.Particle[1];
            var psOrb = MakeClean("VolOrb");
            var volO = psOrb.velocityOverLifetime;
            volO.enabled = true;
            volO.orbitalZ = 1f;
            psOrb.Emit(new ParticleSystem.EmitParams { position = new Vector3(2f, 0f, 0f), velocity = Vector3.zero }, 1);
            psOrb.Simulate(0.1f, false, false, false);
            psOrb.GetParticles(buf);
            LogPV("vol-orbZ", buf[0]);

            psOrb.Clear(false);
            volO.orbitalOffsetX = 1f;
            psOrb.Emit(new ParticleSystem.EmitParams { position = new Vector3(3f, 0f, 0f), velocity = Vector3.zero }, 1);
            psOrb.Simulate(0.1f, false, false, false);
            psOrb.GetParticles(buf);
            LogPV("vol-orbZ-off", buf[0]);

            psOrb.Clear(false);
            volO.orbitalOffsetX = 0f;
            volO.orbitalZ = 0f;
            volO.orbitalX = 1f;
            psOrb.Emit(new ParticleSystem.EmitParams { position = new Vector3(0f, 2f, 0f), velocity = Vector3.zero }, 1);
            psOrb.Simulate(0.1f, false, false, false);
            psOrb.GetParticles(buf);
            LogPV("vol-orbX", buf[0]);

            psOrb.Clear(false);
            volO.orbitalX = 0f;
            volO.orbitalY = 1f;
            psOrb.Emit(new ParticleSystem.EmitParams { position = new Vector3(0f, 0f, 2f), velocity = Vector3.zero }, 1);
            psOrb.Simulate(0.1f, false, false, false);
            psOrb.GetParticles(buf);
            LogPV("vol-orbY", buf[0]);
            Destroy(psOrb.gameObject);
        }

        void RunSeedTests()
        {
            var ps = MakeClean("Seed");
            var m = ps.main;
            m.startSpeed = new ParticleSystem.MinMaxCurve(1f, 5f);
            ps.useAutoRandomSeed = true;
            bool auto1 = ps.useAutoRandomSeed;
            ps.randomSeed = 4242u;
            bool auto2 = ps.useAutoRandomSeed;
            uint seed2 = ps.randomSeed;
            ps.Play(false);
            ps.Emit(2);
            var a = new ParticleSystem.Particle[2];
            ps.GetParticles(a);

            ps.Stop(false, ParticleSystemStopBehavior.StopEmittingAndClear);
            ps.randomSeed = 4242u;
            ps.Play(false);
            ps.Emit(2);
            var b = new ParticleSystem.Particle[2];
            ps.GetParticles(b);

            Conf.Begin("seed-det");
            Conf.Add("auto1", Conf.B(auto1));
            Conf.Add("auto2", Conf.B(auto2));
            Conf.Add("seed2", (int)seed2);
            Conf.Add("sameSeed0", Conf.B(a[0].randomSeed == b[0].randomSeed));
            Conf.Add("sameSeed1", Conf.B(a[1].randomSeed == b[1].randomSeed));
            Conf.Add("sameVel0", Conf.B(Conf.V(a[0].velocity) == Conf.V(b[0].velocity)));
            Conf.Add("sameVel1", Conf.B(Conf.V(a[1].velocity) == Conf.V(b[1].velocity)));
            Conf.End();
            Destroy(ps.gameObject);
        }

        protected override void Step()
        {
            if (Conf.Case == "orbital")
            {
                RunOrbitalTests();
            }
            else
            {
                RunSpaceAndScalingTests();
                RunGravityTests();
                RunVelocityOverLifetimeTests();
                RunLimitVelocityTests();
                RunForceSizeRotColorTests();
                RunSeedTests();
            }
            Finish();
        }
    }
}
