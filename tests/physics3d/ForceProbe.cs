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
        NestedForces();
        RotationLocks();
    }

    static void NestedForces()
    {
        var root = new GameObject();
        var child = new GameObject();
        child.transform.SetParent(root.transform, false);
        root.transform.localRotation = new Quaternion(.10259783f, .20519567f, .3077935f, .9233805f);
        child.transform.localRotation = new Quaternion(.35634834f, .4454354f, .5345225f, .62360954f);
        child.AddComponent<BoxCollider>();
        var body = child.AddComponent<Rigidbody>();
        body.useGravity = false;
        body.angularDrag = 0;
        body.maxAngularVelocity = 100;
        Physics.SyncTransforms();
        body.AddForceAtPosition(Vector3.up, Vector3.right, ForceMode.Impulse);
        body.AddTorque(Vector3.forward, ForceMode.VelocityChange);
        Step(body, "nested");
        Object.DestroyImmediate(root);
    }

    static void RotationLocks()
    {
        var root = new GameObject();
        var child = new GameObject();
        child.transform.SetParent(root.transform, false);
        child.transform.localRotation = Quaternion.AngleAxis(30, Vector3.forward);
        child.AddComponent<BoxCollider>().size = new Vector3(1, 2, 3);
        Physics.SyncTransforms();
        var body = root.AddComponent<Rigidbody>();
        body.mass = 3;
        body.useGravity = false;
        body.angularDrag = 0;
        body.rotation = Quaternion.AngleAxis(60, Vector3.forward);
        var v = new Vector3(1, 2, 3);
        body.angularVelocity = v;
        body.constraints = RigidbodyConstraints.FreezeRotationX;
        Debug.Log($"FORCE existing spin {body.angularVelocity} inertia {body.inertiaTensor}");
        body.angularVelocity = v;
        body.constraints = RigidbodyConstraints.FreezeRotationX;
        Step(body, "explicit spin");

        body.freezeRotation = true;
        Debug.Log($"FORCE frozen spin {body.angularVelocity} inertia {body.inertiaTensor}");
        body.freezeRotation = false;
        body.rotation = Quaternion.identity;
        Physics.SyncTransforms();
        body.angularVelocity = v;
        body.constraints = RigidbodyConstraints.FreezeRotationX;
        Debug.Log($"FORCE compound spin {body.angularVelocity.ToString("F6")} axes {body.inertiaTensorRotation}");
        body.Sleep();
        body.AddTorque(v, ForceMode.Impulse);
        body.freezeRotation = true;
        body.AddTorque(v, ForceMode.Impulse);
        Step(body, "partial then full lock");
        body.Sleep();
        body.AddTorque(v, ForceMode.VelocityChange);
        body.AddTorque(v, ForceMode.Acceleration);
        Step(body, "frozen independent torque");
        body.Sleep();
        body.freezeRotation = false;
        body.rotation = Quaternion.identity;
        body.AddTorque(v, ForceMode.Impulse);
        Step(body, "unlocked");
        Object.DestroyImmediate(root);
    }
}
