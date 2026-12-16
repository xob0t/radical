// Unity 2020.3 batch oracle for Collision.relativeVelocity and Collision.impulse.
// In an empty project put this file in Assets and run -executeMethod ContactVelocityProbe.Run.
using UnityEngine;

[ExecuteAlways]
public class ContactVelocityProbe : MonoBehaviour
{
    int enters;
    Vector3 relative, impulse;
    float speed;

    void OnCollisionEnter(Collision hit)
    {
        ++enters;
        relative = hit.relativeVelocity;
        impulse = hit.impulse;
        var body = GetComponent<Rigidbody>();
        speed = body ? body.velocity.x : 0;
    }

    static void Check(string name, float expectedRelative, float expectedImpulse, float expectedSpeed)
    {
        var ball = new GameObject("ball");
        var box = new GameObject("box");
        ball.transform.position = -1.05f * Vector3.right;
        var round = ball.AddComponent<SphereCollider>();
        round.radius = 0.25f;
        var flat = box.AddComponent<BoxCollider>();
        flat.size = new Vector3(0.1f, 10, 10);
        var material = new PhysicMaterial { bounciness = 0, staticFriction = 0, dynamicFriction = 0 };
        round.sharedMaterial = flat.sharedMaterial = material;
        var a = ball.AddComponent<ContactVelocityProbe>();
        var b = box.AddComponent<ContactVelocityProbe>();
        var sphere = ball.AddComponent<Rigidbody>();
        sphere.mass = 2;
        sphere.useGravity = false;
        sphere.velocity = 100 * Vector3.right;
        sphere.collisionDetectionMode = CollisionDetectionMode.Continuous;
        Rigidbody wall = null;
        if (name == "dynamic" || name == "kinematic")
        {
            sphere.collisionDetectionMode = CollisionDetectionMode.ContinuousDynamic;
            wall = box.AddComponent<Rigidbody>();
            wall.mass = 4;
            wall.useGravity = false;
            wall.isKinematic = name == "kinematic";
            wall.collisionDetectionMode = wall.isKinematic ? CollisionDetectionMode.ContinuousSpeculative
                                                           : CollisionDetectionMode.Continuous;
            if (!wall.isKinematic) wall.velocity = -10 * Vector3.right;
        }

        Physics.SyncTransforms();
        if (name == "queued") sphere.AddForce(20 * Vector3.right, ForceMode.Impulse);
        if (name == "kinematic") wall.MovePosition(-0.2f * Vector3.right);
        Physics.Simulate(0.02f);

        // Impulse follows pair ordering. Both recipients see the same vector.
        Debug.Log($"CONTACT {name} relative={a.relative.x}/{b.relative.x} " +
                  $"impulseMagnitude={a.impulse.magnitude} speed={a.speed}/{b.speed}");
        const float eps = 0.0001f;
        if (a.enters != 1 || b.enters != 1 ||
            (a.relative + expectedRelative * Vector3.right).magnitude > eps ||
            (b.relative - expectedRelative * Vector3.right).magnitude > eps ||
            Mathf.Abs(Mathf.Abs(a.impulse.x) - expectedImpulse) > eps ||
            (a.impulse - b.impulse).magnitude > eps ||
            Mathf.Abs(a.speed - expectedSpeed) > eps || Mathf.Abs(b.speed - expectedSpeed) > eps ||
            Mathf.Abs(sphere.velocity.x - a.speed) > eps || (wall && Mathf.Abs(wall.velocity.x - b.speed) > eps))
            throw new System.Exception("Contact mismatch in " + name);
        DestroyImmediate(ball);
        DestroyImmediate(box);
        DestroyImmediate(material);
    }

    public static void Run()
    {
        Physics.autoSimulation = false;
        Check("static", 100, 200, 0);
        Check("queued", 100, 220, 0);
        Check("dynamic", 110, 440f / 3, 80f / 3);
        Check("kinematic", 100, 220, -10);
    }
}
