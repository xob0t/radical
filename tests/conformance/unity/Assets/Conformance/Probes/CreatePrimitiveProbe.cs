// GameObject.CreatePrimitive: name, active state, cached shared Mesh geometry/bounds,
// MeshRenderer/default material, and matching 3D collider (checked in the physics3d case).
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("create-primitive")]
    public class CreatePrimitiveProbe : Probe
    {
        public override int Frames { get { return 2; } }

        static void CheckDefault(PrimitiveType type)
        {
            GameObject a = GameObject.CreatePrimitive(type);
            GameObject b = GameObject.CreatePrimitive(type);
            MeshFilter mfA = a.GetComponent<MeshFilter>();
            MeshFilter mfB = b.GetComponent<MeshFilter>();
            MeshRenderer mrA = a.GetComponent<MeshRenderer>();
            MeshRenderer mrB = b.GetComponent<MeshRenderer>();
            Mesh mesh = mfA != null ? mfA.sharedMesh : null;

            Conf.Begin("prim");
            Conf.Add("type", type.ToString());
            Conf.Add("name", a.name);
            Conf.Add("active", Conf.B(a.activeSelf));
            Conf.Add("hasMF", Conf.B(mfA != null));
            Conf.Add("hasMesh", Conf.B(mesh != null));
            Conf.Add("sharedMesh", Conf.B(mesh != null && mfB != null && mfB.sharedMesh == mesh));
            Conf.Add("hasMR", Conf.B(mrA != null));
            Conf.Add("mrEnabled", Conf.B(mrA != null && mrA.enabled));
            Conf.Add("hasMat", Conf.B(mrA != null && mrA.sharedMaterial != null));
            Conf.Add("sharedMat", Conf.B(mrA != null && mrB != null && mrA.sharedMaterial == mrB.sharedMaterial));
            if (mesh != null)
            {
                Bounds bounds = mesh.bounds;
                Conf.Add("hasVerts", Conf.B(mesh.vertexCount > 0));
                Conf.Add("hasTris", Conf.B(mesh.triangles.Length > 0 && mesh.triangles.Length % 3 == 0));
                Conf.Add("hasNorms", Conf.B(mesh.normals.Length == mesh.vertexCount));
                Conf.Add("hasUVs", Conf.B(mesh.uv.Length == mesh.vertexCount));
                Conf.Add("bcx", Conf.P(bounds.center.x));
                Conf.Add("bcy", Conf.P(bounds.center.y));
                Conf.Add("bcz", Conf.P(bounds.center.z));
                Conf.Add("bex", Conf.P(bounds.extents.x));
                Conf.Add("bey", Conf.P(bounds.extents.y));
                Conf.Add("bez", Conf.P(bounds.extents.z));
            }
            if (type == PrimitiveType.Cube)
            {
                BoxCollider bc = a.GetComponent<BoxCollider>();
                Conf.Add("hasBox", Conf.B(bc != null));
                if (bc != null)
                {
                    Conf.Add("boxSz", Conf.P(bc.size.x) + "," + Conf.P(bc.size.y) + "," + Conf.P(bc.size.z));
                }
            }
            if (mrA != null)
            {
                Renderer r = a.GetComponent<Renderer>();
                r.enabled = false;
                Conf.Add("disabledMR", Conf.B(!mrA.enabled));
            }
            Conf.End();

            Destroy(a);
            Destroy(b);
        }

        static void CheckPhysics3D(PrimitiveType type)
        {
            GameObject go = GameObject.CreatePrimitive(type);
            Collider col = go.GetComponent<Collider>();
            MeshFilter mf = go.GetComponent<MeshFilter>();

            Conf.Begin("prim3d");
            Conf.Add("type", type.ToString());
            Conf.Add("col", col != null ? col.GetType().Name : "null");
            if (col != null)
            {
                Conf.Add("trigger", Conf.B(col.isTrigger));
                if (col is BoxCollider bc)
                {
                    Conf.Add("center", Conf.P(bc.center.x) + "," + Conf.P(bc.center.y) + "," + Conf.P(bc.center.z));
                    Conf.Add("size", Conf.P(bc.size.x) + "," + Conf.P(bc.size.y) + "," + Conf.P(bc.size.z));
                }
                else if (col is SphereCollider sc)
                {
                    Conf.Add("center", Conf.P(sc.center.x) + "," + Conf.P(sc.center.y) + "," + Conf.P(sc.center.z));
                    Conf.Add("radius", Conf.P(sc.radius));
                }
                else if (col is CapsuleCollider cc)
                {
                    Conf.Add("center", Conf.P(cc.center.x) + "," + Conf.P(cc.center.y) + "," + Conf.P(cc.center.z));
                    Conf.Add("radius", Conf.P(cc.radius));
                    Conf.Add("height", Conf.P(cc.height));
                    Conf.Add("dir", cc.direction);
                }
                else if (col is MeshCollider mc)
                {
                    Conf.Add("convex", Conf.B(mc.convex));
                    Conf.Add("sameMesh", Conf.B(mf != null && mc.sharedMesh == mf.sharedMesh));
                }
            }
            Conf.End();
            Destroy(go);
        }

        protected override void Step()
        {
            PrimitiveType[] all = {
                PrimitiveType.Sphere, PrimitiveType.Capsule, PrimitiveType.Cylinder,
                PrimitiveType.Cube, PrimitiveType.Plane, PrimitiveType.Quad
            };
            if (Conf.Case == "physics3d")
            {
                foreach (var t in all) CheckPhysics3D(t);
            }
            else
            {
                foreach (var t in all) CheckDefault(t);
            }
            Finish();
        }
    }
}
