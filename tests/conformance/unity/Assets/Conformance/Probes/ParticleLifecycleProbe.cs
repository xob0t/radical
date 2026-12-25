using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("particle-lifecycle")]
    public class ParticleLifecycleProbe : Probe
    {
        public override int Frames { get { return 25; } }

        ParticleSystem ratePs;
        ParticleSystem distWorldPs;
        ParticleSystem distLocalPs;
        ParticleSystem delayPs;
        ParticleSystem loopPs;
        ParticleSystem noLoopPs;
        ParticleSystem speedFastPs;
        ParticleSystem speedSlowPs;
        ParticleSystem speedZeroPs;
        ParticleSystem stopCbClearPs;
        ParticleSystem stopCbEmitDiePs;
        ParticleSystem stopCbEmitCapPs;
        ParticleSystem stopCbEmitZeroLifePs;
        ParticleSystem stopCbPauseClearPs;
        ParticleStopCallbackLogger stopCbClearLog;
        ParticleStopCallbackLogger stopCbEmitDieLog;
        ParticleStopCallbackLogger stopCbEmitCapLog;
        ParticleStopCallbackLogger stopCbEmitZeroLifeLog;
        ParticleStopCallbackLogger stopCbPauseClearLog;

        static ParticleSystem MakeClean(string name, bool playOnAwake = false)
        {
            var go = new GameObject(name);
            go.SetActive(false);
            var ps = go.AddComponent<ParticleSystem>();
            var main = ps.main;
            main.playOnAwake = playOnAwake;
            main.duration = 1f;
            main.loop = true;
            main.startLifetime = 2f;
            main.startSpeed = 0f;
            main.startSize = 1f;
            main.startRotation = 0f;
            main.gravityModifier = 0f;
            main.maxParticles = 100;
            main.simulationSpace = ParticleSystemSimulationSpace.Local;
            main.simulationSpeed = 1f;
            main.cullingMode = ParticleSystemCullingMode.AlwaysSimulate;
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

        static void LogState(string tag, ParticleSystem ps)
        {
            Conf.Begin(tag);
            Conf.Add("playing", Conf.B(ps.isPlaying));
            Conf.Add("emitting", Conf.B(ps.isEmitting));
            Conf.Add("paused", Conf.B(ps.isPaused));
            Conf.Add("stopped", Conf.B(ps.isStopped));
            Conf.Add("alive", Conf.B(ps.IsAlive(false)));
            Conf.Add("aliveTree", Conf.B(ps.IsAlive(true)));
            Conf.Add("time", Conf.F(ps.time));
            Conf.Add("total", Conf.F(ps.totalTime));
            Conf.Add("count", ps.particleCount);
            Conf.End();
        }

        static void LogParticle(string tag, ParticleSystem.Particle p)
        {
            Conf.Begin(tag);
            Conf.Add("pos", Conf.V(p.position));
            Conf.Add("vel", Conf.V(p.velocity));
            Conf.Add("size", Conf.V(p.startSize3D));
            Conf.Add("rot", Conf.V(p.rotation3D));
            Conf.Add("ang", Conf.V(p.angularVelocity3D));
            Conf.Add("rem", Conf.F(p.remainingLifetime));
            Conf.Add("life", Conf.F(p.startLifetime));
            Conf.Add("col", p.startColor.r + "," + p.startColor.g + "," + p.startColor.b + "," + p.startColor.a);
            Conf.End();
        }

        void RunPlaybackTests()
        {
            var ps = MakeClean("Playback");
            LogState("pb-init", ps);

            // Play from stopped (fresh stopped system).
            var psFresh = MakeClean("PlaybackFresh");
            psFresh.Play(false);
            psFresh.time = 0.4f;
            psFresh.Play(false);
            LogState("pb-play-fresh-already", psFresh);
            Destroy(psFresh.gameObject);

            // Pause while stopped.
            ps.Pause(false);
            LogState("pb-pause-stopped", ps);

            // Play from stopped.
            ps.Play(false);
            LogState("pb-play", ps);

            // Play while already playing with 0 particles after advancing time.
            ps.time = 0.4f;
            ps.Play(false);
            LogState("pb-play-already-empty", ps);

            // Emit and Play while already playing with live particles.
            ps.Emit(2);
            ps.time = 0.4f;
            ps.Play(false);
            LogState("pb-play-already-live", ps);

            // Pause while playing, then resume with Play.
            ps.time = 0.3f;
            ps.Pause(false);
            LogState("pb-paused", ps);
            ps.Play(false);
            LogState("pb-resumed", ps);

            // Stop(StopEmitting) while particles are alive.
            ps.time = 0.6f;
            ps.Stop(false, ParticleSystemStopBehavior.StopEmitting);
            LogState("pb-stop-emitting-live", ps);

            // Pause while stopping (particles alive, not emitting).
            ps.Pause(false);
            LogState("pb-pause-after-stop-emit", ps);

            // Play after Pause while stopping.
            ps.Play(false);
            LogState("pb-play-after-pause-stop", ps);

            // Stop(StopEmitting) then Play directly (no pause).
            ps.Stop(false, ParticleSystemStopBehavior.StopEmitting);
            ps.Play(false);
            LogState("pb-play-after-stop-emit", ps);

            // Stop(StopEmitting) then Clear.
            ps.Stop(false, ParticleSystemStopBehavior.StopEmitting);
            ps.Clear(false);
            LogState("pb-stop-emit-then-clear", ps);

            // Stop(StopEmitting) when empty.
            ps.Play(false);
            ps.time = 0.5f;
            ps.Stop(false, ParticleSystemStopBehavior.StopEmitting);
            LogState("pb-stop-emit-empty", ps);

            // Stop(StopEmittingAndClear) with live particles.
            ps.Play(false);
            ps.Emit(3);
            ps.time = 0.5f;
            ps.Stop(false, ParticleSystemStopBehavior.StopEmittingAndClear);
            LogState("pb-stop-clear", ps);

            // Clear while playing.
            ps.Play(false);
            ps.Emit(3);
            ps.time = 0.5f;
            ps.Clear(false);
            LogState("pb-clear-playing", ps);

            // Clear while paused.
            ps.Emit(2);
            ps.Pause(false);
            ps.Clear(false);
            LogState("pb-clear-paused", ps);

            // Stop at time != 0 -> Pause -> Play.
            ps.Play(false);
            ps.time = 0.5f;
            ps.Stop(false, ParticleSystemStopBehavior.StopEmittingAndClear);
            ps.Pause(false);
            LogState("pb-stop-nonzero-pause", ps);
            ps.Play(false);
            LogState("pb-stop-nonzero-pause-play", ps);

            // Time setter (stopped vs playing, negative, past duration on loop vs non-loop).
            ps.Stop(false, ParticleSystemStopBehavior.StopEmittingAndClear);
            ps.time = 0.35f;
            LogState("pb-time-stopped", ps);
            ps.Play(false);
            ps.time = -0.5f;
            LogState("pb-time-neg", ps);
            ps.time = 2.5f;
            LogState("pb-time-over-loop", ps);
            var main = ps.main;
            main.loop = false;
            ps.time = 2.5f;
            LogState("pb-time-over-noloop", ps);
            Destroy(ps.gameObject);

            // Hierarchy withChildren = false vs true.
            var parent = MakeClean("Parent");
            var child = MakeClean("Child");
            child.transform.SetParent(parent.transform, false);
            parent.Play(false);
            LogState("hier-play-false-p", parent);
            LogState("hier-play-false-c", child);
            parent.Play(true);
            LogState("hier-play-true-c", child);
            parent.Pause(false);
            LogState("hier-pause-false-p", parent);
            LogState("hier-pause-false-c", child);
            parent.Pause(true);
            LogState("hier-pause-true-c", child);
            parent.Stop(true, ParticleSystemStopBehavior.StopEmittingAndClear);
            child.Emit(2);
            LogState("hier-child-emit-p", parent);
            LogState("hier-child-emit-c", child);
            parent.Clear(false);
            LogState("hier-clear-false-c", child);
            parent.Clear(true);
            LogState("hier-clear-true-c", child);
            parent.Simulate(0.25f, false, true, false);
            LogState("hier-sim-false-p", parent);
            LogState("hier-sim-false-c", child);
            parent.Simulate(0.25f, true, true, false);
            LogState("hier-sim-true-c", child);
            Destroy(parent.gameObject);

            // playOnAwake enable / disable / re-enable.
            var awakePs = MakeClean("AwakeToggle", playOnAwake: true);
            LogState("poa-first-active", awakePs);
            awakePs.Emit(2);
            awakePs.Simulate(0.25f, false, false, false);
            awakePs.Play(false);
            LogState("poa-before-disable", awakePs);
            awakePs.gameObject.SetActive(false);
            LogState("poa-disabled", awakePs);
            awakePs.gameObject.SetActive(true);
            LogState("poa-reenabled", awakePs);
            Destroy(awakePs.gameObject);
        }

        void RunSimulateTests()
        {
            var ps = MakeClean("Sim");
            ps.Simulate(0f, false, true, false);
            LogState("sim-zero-restart", ps);

            var ps2 = MakeClean("SimNoRestart");
            ps2.Simulate(0f, false, false, false);
            LogState("sim-zero-norestart", ps2);
            Destroy(ps2.gameObject);

            // Step forward then negative t.
            ps.Simulate(0.5f, false, true, false);
            LogState("sim-05", ps);
            ps.Simulate(-0.25f, false, false, false);
            LogState("sim-neg", ps);

            // Continuation vs restart.
            ps.Simulate(0.25f, false, false, false);
            LogState("sim-cont", ps);
            ps.Simulate(0.125f, false, true, false);
            LogState("sim-restart-0125", ps);
            Destroy(ps.gameObject);

            // fixedTimeStep = false vs true with gravity.
            var psSingle = MakeClean("SimSingle");
            var psFixed = MakeClean("SimFixed");
            var m1 = psSingle.main;
            m1.gravityModifier = 1f;
            var m2 = psFixed.main;
            m2.gravityModifier = 1f;
            psSingle.Emit(1);
            psFixed.Emit(1);
            psSingle.Simulate(0.2f, false, false, false);
            psFixed.Simulate(0.2f, false, false, true);
            var buf1 = new ParticleSystem.Particle[1];
            var buf2 = new ParticleSystem.Particle[1];
            psSingle.GetParticles(buf1);
            psFixed.GetParticles(buf2);
            Conf.Begin("sim-fixed-cmp");
            Conf.Add("singleY", Conf.F(buf1[0].position.y));
            Conf.Add("singleVy", Conf.F(buf1[0].velocity.y));
            Conf.Add("fixedY", Conf.F(buf2[0].position.y));
            Conf.Add("fixedVy", Conf.F(buf2[0].velocity.y));
            Conf.Add("samePos", Conf.B(buf1[0].position.y == buf2[0].position.y));
            Conf.End();

            // Multi-step 4 x 0.05 vs 1 x 0.2.
            var psMulti = MakeClean("SimMulti");
            var mm = psMulti.main;
            mm.gravityModifier = 1f;
            psMulti.Emit(1);
            for (int i = 0; i < 4; i++) psMulti.Simulate(0.05f, false, false, false);
            var bufM = new ParticleSystem.Particle[1];
            psMulti.GetParticles(bufM);
            Conf.Begin("sim-multi");
            Conf.Add("y", Conf.F(bufM[0].position.y));
            Conf.Add("vy", Conf.F(bufM[0].velocity.y));
            Conf.Add("time", Conf.F(psMulti.time));
            Conf.End();
            Destroy(psSingle.gameObject);
            Destroy(psFixed.gameObject);
            Destroy(psMulti.gameObject);

            // Non-looping Simulate past duration until particles die.
            var psNL = MakeClean("SimNonLoop");
            var mnl = psNL.main;
            mnl.loop = false;
            mnl.duration = 0.5f;
            mnl.startLifetime = 0.25f;
            var enl = psNL.emission;
            enl.SetBursts(new[] { new ParticleSystem.Burst(0f, 2) });
            psNL.Simulate(0.1f, false, true, false);
            LogState("sim-nl-mid", psNL);
            psNL.Simulate(0.5f, false, false, false);
            LogState("sim-nl-done", psNL);
            Destroy(psNL.gameObject);

            // Simulate with simulationSpeed = 2.
            var psSpd = MakeClean("SimSpeed");
            var ms = psSpd.main;
            ms.simulationSpeed = 2f;
            var ep = new ParticleSystem.EmitParams { velocity = new Vector3(1f, 0f, 0f) };
            psSpd.Emit(ep, 1);
            psSpd.Simulate(0.25f, false, false, false);
            var bufS = new ParticleSystem.Particle[1];
            psSpd.GetParticles(bufS);
            Conf.Begin("sim-speed");
            Conf.Add("time", Conf.F(psSpd.time));
            Conf.Add("x", Conf.F(bufS[0].position.x));
            Conf.End();
            Destroy(psSpd.gameObject);
        }

        void RunEmitTests()
        {
            // Emit while stopped, paused, playing.
            var ps = MakeClean("EmitStates");
            ps.Emit(1);
            LogState("emit-stopped", ps);
            ps.Play(false);
            ps.Pause(false);
            ps.Emit(1);
            LogState("emit-paused", ps);
            ps.Play(false);
            ps.Emit(1);
            LogState("emit-playing", ps);
            ps.Emit(0);
            ps.Emit(-2);
            Conf.Begin("emit-zero-neg");
            Conf.Add("count", ps.particleCount);
            Conf.End();
            var m = ps.main;
            m.maxParticles = 4;
            ps.Emit(10);
            Conf.Begin("emit-cap");
            Conf.Add("count", ps.particleCount);
            Conf.End();
            Destroy(ps.gameObject);

            // EmitParams full fields.
            var epPs = MakeClean("EmitParams");
            var ep = new ParticleSystem.EmitParams
            {
                position = new Vector3(1f, 2f, 3f),
                velocity = new Vector3(4f, 5f, 6f),
                startSize = 2.5f,
                startLifetime = 3.5f,
                startColor = new Color32(10, 20, 30, 40),
                rotation = 45f,
                angularVelocity = 90f,
                randomSeed = 777u
            };
            epPs.Emit(ep, 1);
            var buf = new ParticleSystem.Particle[4];
            int got = epPs.GetParticles(buf);
            Conf.Begin("ep-basic-meta");
            Conf.Add("got", got);
            Conf.Add("seed", (int)buf[0].randomSeed);
            Conf.End();
            LogParticle("ep-basic", buf[0]);

            // Step after EmitParams to verify kinematics and angular velocity.
            epPs.Simulate(0.5f, false, false, false);
            epPs.GetParticles(buf);
            LogParticle("ep-basic-step", buf[0]);

            // EmitParams 3D fields.
            epPs.Clear(false);
            var ep3 = new ParticleSystem.EmitParams
            {
                startSize3D = new Vector3(1.5f, 2.5f, 3.5f),
                rotation3D = new Vector3(15f, 30f, 45f),
                angularVelocity3D = new Vector3(10f, 20f, 30f),
                startLifetime = 4f
            };
            epPs.Emit(ep3, 1);
            epPs.GetParticles(buf);
            LogParticle("ep-3d", buf[0]);
            epPs.Simulate(0.5f, false, false, false);
            epPs.GetParticles(buf);
            LogParticle("ep-3d-step", buf[0]);

            // EmitParams applyShapeToPosition = false vs true.
            epPs.Clear(false);
            var sh = epPs.shape;
            sh.enabled = true;
            sh.shapeType = ParticleSystemShapeType.Box;
            sh.scale = Vector3.zero;
            sh.position = new Vector3(10f, 0f, 0f);
            var epNoShape = new ParticleSystem.EmitParams
            {
                position = new Vector3(1f, 2f, 3f),
                applyShapeToPosition = false
            };
            epPs.Emit(epNoShape, 1);
            var epWithShape = new ParticleSystem.EmitParams
            {
                position = new Vector3(1f, 2f, 3f),
                applyShapeToPosition = true
            };
            epPs.Emit(epWithShape, 1);
            var epDefaultPos = new ParticleSystem.EmitParams
            {
                startSize = 2f
            };
            epPs.Emit(epDefaultPos, 1);
            got = epPs.GetParticles(buf);
            Conf.Begin("ep-shape");
            Conf.Add("got", got);
            Conf.Add("p0", Conf.V(buf[0].position));
            Conf.Add("p1", Conf.V(buf[1].position));
            Conf.Add("p2", Conf.V(buf[2].position));
            Conf.End();

            // EmitParams cap and 0. (Passing negative count to Emit(EmitParams, count) crashes Unity 6.)
            epPs.Clear(false);
            var epm = epPs.main;
            epm.maxParticles = 2;
            epPs.Emit(epNoShape, 0);
            Conf.Begin("ep-edge");
            Conf.Add("zero", epPs.particleCount);
            epPs.Emit(epNoShape, 5);
            Conf.Add("capped", epPs.particleCount);
            Conf.End();
            Destroy(epPs.gameObject);
        }

        void RunGetSetParticlesTests()
        {
            var ps = MakeClean("GetSet");
            for (int i = 0; i < 5; i++)
            {
                var ep = new ParticleSystem.EmitParams
                {
                    position = new Vector3(i + 1, 0f, 0f),
                    startLifetime = 4f
                };
                ps.Emit(ep, 1);
            }
            // Buffer smaller than particleCount.
            var small = new ParticleSystem.Particle[2];
            int nSmall = ps.GetParticles(small);
            Conf.Begin("gs-small");
            Conf.Add("n", nSmall);
            Conf.Add("x0", Conf.F(small[0].position.x));
            Conf.Add("x1", Conf.F(small[1].position.x));
            Conf.End();

            // size & offset overloads.
            var buf = new ParticleSystem.Particle[5];
            int nOff = ps.GetParticles(buf, 2, 3);
            int nPast = ps.GetParticles(buf, 3, 4);
            int nZero = ps.GetParticles(buf, 0, 0);
            Conf.Begin("gs-offset");
            Conf.Add("nOff", nOff);
            Conf.Add("nPast", nPast);
            Conf.Add("nZero", nZero);
            Conf.Add("pastX", Conf.F(buf[0].position.x));
            Conf.End();

            // Mutate all fields and step via Simulate.
            var mut = new ParticleSystem.Particle[1];
            ps.GetParticles(mut, 1, 0);
            mut[0].position = new Vector3(2f, 3f, 4f);
            mut[0].velocity = new Vector3(1f, -2f, 0.5f);
            mut[0].startLifetime = 10f;
            mut[0].remainingLifetime = 6f;
            mut[0].startSize3D = new Vector3(2f, 3f, 4f);
            mut[0].startColor = new Color32(11, 22, 33, 44);
            mut[0].rotation3D = new Vector3(10f, 20f, 30f);
            mut[0].angularVelocity3D = new Vector3(4f, 8f, 12f);
            ps.SetParticles(mut, 1);
            ps.Simulate(0.5f, false, false, false);
            var after = new ParticleSystem.Particle[1];
            int nAfter = ps.GetParticles(after);
            Conf.Begin("gs-mut-meta");
            Conf.Add("n", nAfter);
            Conf.End();
            LogParticle("gs-mut", after[0]);

            // SetParticles with remainingLifetime = 0.
            mut[0].remainingLifetime = 0f;
            ps.SetParticles(mut, 1);
            int beforeStep = ps.particleCount;
            ps.Simulate(0.05f, false, false, false);
            Conf.Begin("gs-dead-life");
            Conf.Add("before", beforeStep);
            Conf.Add("after", ps.particleCount);
            Conf.End();

            // SetParticles size = 0 and size = -1.
            var two = new ParticleSystem.Particle[2];
            for (int i = 0; i < 2; i++)
            {
                two[i].position = new Vector3(i + 10, 0f, 0f);
                two[i].startLifetime = two[i].remainingLifetime = 5f;
                two[i].startSize = 1f;
            }
            ps.SetParticles(two, -1);
            int allCount = ps.particleCount;
            ps.SetParticles(two, 0);
            int zeroCount = ps.particleCount;
            Conf.Begin("gs-neg-zero");
            Conf.Add("all", allCount);
            Conf.Add("zero", zeroCount);
            Conf.End();
            Destroy(ps.gameObject);
        }

        void RunBurstTests()
        {
            var ps = MakeClean("Bursts");
            var m = ps.main;
            m.duration = 1f;
            m.loop = false;
            m.startLifetime = 5f;
            var em = ps.emission;
            var b0 = new ParticleSystem.Burst(0f, 2); // default cycleCount = 1
            var b1 = new ParticleSystem.Burst(0.1f, 3, 3, 0.1f); // cycleCount = 3
            var b2 = new ParticleSystem.Burst(0.2f, 4, 0, 0.1f); // cycleCount = 0 (infinite)
            b2.probability = 1f;
            var b3 = new ParticleSystem.Burst(0f, 5);
            b3.probability = 0f;
            em.SetBursts(new[] { b0, b1, b2, b3 });

            var readBack = new ParticleSystem.Burst[em.burstCount];
            int got = em.GetBursts(readBack);
            Conf.Begin("burst-rt");
            Conf.Add("count", got);
            for (int i = 0; i < got; i++)
            {
                Conf.Add("t" + i, Conf.F(readBack[i].time));
                Conf.Add("c" + i, readBack[i].cycleCount);
                Conf.Add("i" + i, Conf.F(readBack[i].repeatInterval));
                Conf.Add("p" + i, Conf.F(readBack[i].probability));
                Conf.Add("k" + i, Conf.F(readBack[i].count.constant));
            }
            Conf.End();

            // Single-cycle default burst (must emit ONCE, not infinitely!).
            var psOne = MakeClean("BurstOne");
            var emOne = psOne.emission;
            emOne.SetBursts(new[] { new ParticleSystem.Burst(0f, 3) });
            psOne.Simulate(0.05f, false, true, false);
            int c1 = psOne.particleCount;
            psOne.Simulate(0.25f, false, false, false);
            int c2 = psOne.particleCount;
            Conf.Begin("burst-single");
            Conf.Add("at005", c1);
            Conf.Add("at030", c2);
            Conf.End();
            Destroy(psOne.gameObject);

            // Multi-cycle burst (3 cycles at 0, 0.1, 0.2).
            var psMulti = MakeClean("BurstMulti");
            var emMulti = psMulti.emission;
            emMulti.SetBursts(new[] { new ParticleSystem.Burst(0f, 2, 3, 0.1f) });
            psMulti.Simulate(0.05f, false, true, false);
            int m0 = psMulti.particleCount;
            psMulti.Simulate(0.1f, false, false, false);
            int m1 = psMulti.particleCount;
            psMulti.Simulate(0.1f, false, false, false);
            int m2 = psMulti.particleCount;
            psMulti.Simulate(0.1f, false, false, false);
            int m3 = psMulti.particleCount;
            Conf.Begin("burst-multi");
            Conf.Add("t005", m0);
            Conf.Add("t015", m1);
            Conf.Add("t025", m2);
            Conf.Add("t035", m3);
            Conf.End();
            Destroy(psMulti.gameObject);

            // Infinite-cycle burst (cycleCount = 0, interval 0.1).
            var psInf = MakeClean("BurstInf");
            var emInf = psInf.emission;
            emInf.SetBursts(new[] { new ParticleSystem.Burst(0f, 2, 0, 0.1f) });
            psInf.Simulate(0.35f, false, true, false);
            Conf.Begin("burst-inf");
            Conf.Add("at035", psInf.particleCount);
            Conf.End();
            Destroy(psInf.gameObject);

            // Probability 0 burst emits nothing.
            var psProb = MakeClean("BurstProb");
            var emProb = psProb.emission;
            var bp = new ParticleSystem.Burst(0f, 10);
            bp.probability = 0f;
            emProb.SetBursts(new[] { bp });
            psProb.Simulate(0.1f, false, true, false);
            Conf.Begin("burst-prob0");
            Conf.Add("count", psProb.particleCount);
            Conf.End();
            Destroy(psProb.gameObject);
            Destroy(ps.gameObject);
        }

        static ParticleSystem MakeStopCallbackSystem(string name, out ParticleStopCallbackLogger log)
        {
            var ps = MakeClean(name);
            var m = ps.main;
            m.loop = false;
            m.duration = 1f;
            m.startLifetime = 0.04f;
            m.stopAction = ParticleSystemStopAction.Callback;
            log = ps.gameObject.AddComponent<ParticleStopCallbackLogger>();
            log.startFrame = Time.frameCount;
            return ps;
        }

        void SetupStopActionCallbackTests()
        {
            // (a) Stop(StopEmitting) with live particle, then Clear().
            stopCbClearPs = MakeStopCallbackSystem("StopCbClear", out stopCbClearLog);
            stopCbClearPs.Play(false);
            stopCbClearPs.Emit(1);
            stopCbClearPs.Stop(false, ParticleSystemStopBehavior.StopEmitting);
            stopCbClearPs.Clear(false);
            LogState("scb-a-after", stopCbClearPs);

            // (b) Emit(1) on a stopped system, then let the particle die across frames.
            stopCbEmitDiePs = MakeStopCallbackSystem("StopCbEmitDie", out stopCbEmitDieLog);
            stopCbEmitDiePs.Emit(1);
            LogState("scb-b-after", stopCbEmitDiePs);

            // (c1) Emit(1) when at maxParticles == 0 on a stopped system.
            stopCbEmitCapPs = MakeStopCallbackSystem("StopCbEmitCap", out stopCbEmitCapLog);
            var mc = stopCbEmitCapPs.main;
            mc.maxParticles = 0;
            stopCbEmitCapPs.Emit(1);
            LogState("scb-c-cap-after", stopCbEmitCapPs);

            // (c2) Emit(1) with startLifetime == 0 on a stopped system.
            stopCbEmitZeroLifePs = MakeStopCallbackSystem("StopCbEmitZeroLife", out stopCbEmitZeroLifeLog);
            var mz = stopCbEmitZeroLifePs.main;
            mz.startLifetime = 0f;
            stopCbEmitZeroLifePs.Emit(1);
            LogState("scb-c-zlife-after", stopCbEmitZeroLifePs);

            // (d) Pause() on a stopped system, then Clear().
            stopCbPauseClearPs = MakeStopCallbackSystem("StopCbPauseClear", out stopCbPauseClearLog);
            stopCbPauseClearPs.Pause(false);
            stopCbPauseClearPs.Clear(false);
            LogState("scb-d-after", stopCbPauseClearPs);
        }

        void SetupFrameEmitters()
        {
            // Rate over time: 25/s at 64 fps (~0.390625 particles/frame).
            ratePs = MakeClean("RateOverTime");
            var emR = ratePs.emission;
            emR.rateOverTime = 25f;
            ratePs.Play(false);

            // Rate over distance: World vs Local space.
            distWorldPs = MakeClean("DistWorld");
            var mW = distWorldPs.main;
            mW.simulationSpace = ParticleSystemSimulationSpace.World;
            var emW = distWorldPs.emission;
            emW.rateOverDistance = 2f;
            distWorldPs.Play(false);

            distLocalPs = MakeClean("DistLocal");
            var mL = distLocalPs.main;
            mL.simulationSpace = ParticleSystemSimulationSpace.Local;
            var emL = distLocalPs.emission;
            emL.rateOverDistance = 2f;
            distLocalPs.Play(false);

            // Start delay = 0.1s with burst of 3 at t=0.
            delayPs = MakeClean("StartDelay");
            var mD = delayPs.main;
            mD.startDelay = 0.1f;
            var emD = delayPs.emission;
            emD.SetBursts(new[] { new ParticleSystem.Burst(0f, 3) });
            delayPs.Play(false);

            // Loop vs Non-loop at duration = 0.2s, startLifetime = 0.1s, burst of 2 at t=0.
            loopPs = MakeClean("Loop");
            var mLp = loopPs.main;
            mLp.duration = 0.2f;
            mLp.loop = true;
            mLp.startLifetime = 0.1f;
            var emLp = loopPs.emission;
            emLp.SetBursts(new[] { new ParticleSystem.Burst(0f, 2) });
            loopPs.Play(false);

            noLoopPs = MakeClean("NoLoop");
            var mNl = noLoopPs.main;
            mNl.duration = 0.2f;
            mNl.loop = false;
            mNl.startLifetime = 0.1f;
            var emNl = noLoopPs.emission;
            emNl.SetBursts(new[] { new ParticleSystem.Burst(0f, 2) });
            noLoopPs.Play(false);

            // Simulation speed: 2x, 0.5x, 0x.
            speedFastPs = MakeClean("SpeedFast");
            var mSf = speedFastPs.main;
            mSf.simulationSpeed = 2f;
            speedFastPs.Play(false);
            speedFastPs.Emit(new ParticleSystem.EmitParams { velocity = new Vector3(1f, 0f, 0f) }, 1);

            speedSlowPs = MakeClean("SpeedSlow");
            var mSs = speedSlowPs.main;
            mSs.simulationSpeed = 0.5f;
            speedSlowPs.Play(false);
            speedSlowPs.Emit(new ParticleSystem.EmitParams { velocity = new Vector3(1f, 0f, 0f) }, 1);

            speedZeroPs = MakeClean("SpeedZero");
            var mSz = speedZeroPs.main;
            mSz.simulationSpeed = 0f;
            speedZeroPs.Play(false);
            speedZeroPs.Emit(new ParticleSystem.EmitParams { velocity = new Vector3(1f, 0f, 0f) }, 1);
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                RunPlaybackTests();
                RunSimulateTests();
                RunEmitTests();
                RunGetSetParticlesTests();
                RunBurstTests();
                SetupStopActionCallbackTests();
                SetupFrameEmitters();
                return;
            }

            // Move distance emitters by 0.5 units per frame for frames 1..10 (total 5 units).
            if (Frame >= 1 && Frame <= 10)
            {
                var p = new Vector3(Frame * 0.5f, 0f, 0f);
                distWorldPs.transform.position = p;
                distLocalPs.transform.position = p;
            }

            if (Frame == 3 || Frame == 7 || Frame == 12 || Frame == 18)
            {
                Conf.Begin("frame-emit-" + Frame);
                Conf.Add("rate", ratePs.particleCount);
                Conf.Add("distW", distWorldPs.particleCount);
                Conf.Add("distL", distLocalPs.particleCount);
                Conf.End();

                LogState("frame-delay-" + Frame, delayPs);
                LogState("frame-loop-" + Frame, loopPs);
                LogState("frame-noloop-" + Frame, noLoopPs);
            }

            if (Frame == 10)
            {
                var b = new ParticleSystem.Particle[1];
                speedFastPs.GetParticles(b);
                float xf = b[0].position.x;
                speedSlowPs.GetParticles(b);
                float xs = b[0].position.x;
                speedZeroPs.GetParticles(b);
                float xz = b[0].position.x;
                Conf.Begin("frame-speed");
                Conf.Add("fastT", Conf.F(speedFastPs.time));
                Conf.Add("fastX", Conf.F(xf));
                Conf.Add("slowT", Conf.F(speedSlowPs.time));
                Conf.Add("slowX", Conf.F(xs));
                Conf.Add("zeroT", Conf.F(speedZeroPs.time));
                Conf.Add("zeroX", Conf.F(xz));
                Conf.End();
            }

            if (Frame == 18)
            {
                Conf.Begin("stop-cb-summary");
                Conf.Add("a", stopCbClearLog.calls);
                Conf.Add("aFrame", stopCbClearLog.firstFrame);
                Conf.Add("b", stopCbEmitDieLog.calls);
                Conf.Add("bFrame", stopCbEmitDieLog.firstFrame);
                Conf.Add("cCap", stopCbEmitCapLog.calls);
                Conf.Add("cCapFrame", stopCbEmitCapLog.firstFrame);
                Conf.Add("cZlife", stopCbEmitZeroLifeLog.calls);
                Conf.Add("cZlifeFrame", stopCbEmitZeroLifeLog.firstFrame);
                Conf.Add("d", stopCbPauseClearLog.calls);
                Conf.Add("dFrame", stopCbPauseClearLog.firstFrame);
                Conf.End();
                LogState("scb-a-end", stopCbClearPs);
                LogState("scb-b-end", stopCbEmitDiePs);
                LogState("scb-c-cap-end", stopCbEmitCapPs);
                LogState("scb-c-zlife-end", stopCbEmitZeroLifePs);
                LogState("scb-d-end", stopCbPauseClearPs);
                Finish();
            }
        }
    }
}
