// Unity 2020 editor oracle for rigidbody_test.cpp. Run in an empty batch project (docs/physics3d.md).
using UnityEngine;

public static class ForceProbe
{
    static void Step(Rigidbody body, string label)
    {
        bool asleep = body.IsSleeping();
        Physics.Simulate(0.02f);
        Debug.Log($"FORCE {label} asleepBeforeStep={asleep} v={body.velocity.ToString("F6")} " +
                  $"w={body.angularVelocity.ToString("F6")}");
    }

    public static void Run()
    {
        Physics.autoSimulation = false;
        var go = new GameObject();
        var box = go.AddComponent<BoxCollider>();
        box.size = new Vector3(1, 2, 3);
        box.center = Vector3.right;
        var body = go.AddComponent<Rigidbody>();
        body.mass = 3;
        body.useGravity = false;
        body.angularDrag = 0;
        body.maxAngularVelocity = 100;
        Physics.SyncTransforms();
        var force = 3 * Vector3.up;
        var torque = 6 * Vector3.forward;
        foreach (ForceMode mode in System.Enum.GetValues(typeof(ForceMode)))
        {
            body.position = 10 * Vector3.right;
            body.rotation = Quaternion.identity;
            body.Sleep();
            body.AddForceAtPosition(force, 13 * Vector3.right, mode);
            Step(body, $"{(int)mode} {mode} point");
            body.rotation = Quaternion.identity;
            body.Sleep();
            body.AddForce(force, mode);
            body.AddTorque(torque, mode);
            Step(body, $"{(int)mode} {mode} direct");
        }

        body.Sleep();
        body.AddForce(Vector3.zero);
        body.AddTorque(Vector3.zero);
        Debug.Log($"FORCE zero asleep={body.IsSleeping()}");
        body.WakeUp();
        Debug.Log($"FORCE wake asleep={body.IsSleeping()}");
        body.rotation = Quaternion.identity;
        body.AddForce(force, ForceMode.Impulse);
        body.AddTorque(torque, ForceMode.Impulse);
        body.mass = 6;
        Step(body, "mass change");
        body.Sleep();
        body.rotation = Quaternion.Euler(0, 90, 0);
        body.AddRelativeForce(torque, ForceMode.Impulse);
        body.AddRelativeTorque(torque, ForceMode.Impulse);
        body.rotation = Quaternion.identity;
        Step(body, "relative");
        body.Sleep();
        body.isKinematic = true;
        body.WakeUp();
        body.AddForceAtPosition(force, Vector3.zero, ForceMode.Impulse);
        Step(body, "kinematic");
        Object.DestroyImmediate(go);
    }
}
