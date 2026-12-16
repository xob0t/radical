using System.IO;
using UnityEditor;

namespace RadicalConformance
{
    static class ResourceRequestSetup
    {
        [ProbeSetup]
        static void Setup(ResourceRequestProbe probe)
        {
            string dir = ConformanceBuild.Gen + "/Resources";
            Directory.CreateDirectory(dir);
            foreach (string name in new[] { "Cold", "Warm" })
            {
                string path = dir + "/" + name + ".txt";
                File.WriteAllText(path, name);
                AssetDatabase.ImportAsset(path);
            }
        }
    }
}
