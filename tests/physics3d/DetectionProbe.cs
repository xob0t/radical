// Unity 2020 editor oracle for Rigidbody.detectCollisions. Run in an empty project (docs/physics3d.md).
using UnityEngine;

public static class DetectionProbe
{
    public static void Run()
    {
        Physics.autoSimulation = false;
        Physics.autoSyncTransforms = false;
        var node = new GameObject("Offset sphere");
        var sphere = node.AddComponent<SphereCollider>();
        sphere.center = Vector3.up * .1f;
        sphere.radius = .12f;
        var body = node.AddComponent<Rigidbody>();
        body.useGravity = false;
        body.mass = 3;
        Physics.SyncTransforms();
        foreach (bool on in new[] { true, false, true })
        {
            body.detectCollisions = on;
            bool hit = Physics.Raycast(Vector3.back, Vector3.forward, 2);
            Physics.SyncTransforms();
            body.AddTorque(Vector3.right * .1f, ForceMode.Impulse);
            Physics.Simulate(1f / 60);
            Debug.Log($"DETECTION {on} hit={hit} com={body.centerOfMass.y:F6} " +
                      $"inertia={body.inertiaTensor.x:F6} spin={body.angularVelocity.x:F6}");
            body.Sleep();
        }
        Physics.Simulate(.02f);
        body.detectCollisions = false;
        Physics.Simulate(.02f);
        Debug.Log("DETECTION isolated sleeping=" + body.IsSleeping());
        body.mass = 6;
        Physics.SyncTransforms();
        body.AddTorque(Vector3.right * .2f, ForceMode.Impulse);
        Physics.Simulate(1f / 60);
        Debug.Log($"DETECTION changed inertia={body.inertiaTensor.x:F6} spin={body.angularVelocity.x:F6}");
        node.transform.position = Vector3.right * 3;
        body.detectCollisions = true;
        Debug.Log("DETECTION pending hit=" + Physics.Raycast(Vector3.back, Vector3.forward, 2));
        Object.DestroyImmediate(node);
    }
}
