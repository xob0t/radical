using System;
using System.Reflection;

namespace Radical.Fmod
{
    // Exercise both managed gate types without playing a voice or opening a bank.
    // Each line in: stopping (0/1), space, events JSON. Out: transition and placement (0/1).
    static class ConditionProbe
    {
        static void Main()
        {
            const BindingFlags flags = BindingFlags.NonPublic | BindingFlags.Instance;
            var stopping = typeof(FmodInstance).GetField("stopping", flags);
            var transition = typeof(FmodInstance).GetMethod("TransitionConditionsHold", flags);
            var placement = typeof(FmodInstance).GetMethod("PlacementConditionsHold", flags);
            string row;
            while ((row = Console.ReadLine()) != null)
            {
                FmodRuntime.Data = FmodJson.Deserialize(row.Substring(2));
                var data = FmodRuntime.Data.events[0];
                var instance = new FmodInstance();
                instance.Reset(new FmodEvent { Data = data, CapabilitiesReady = true });
                stopping.SetValue(instance, row[0] == '1');
                bool t = (bool)transition.Invoke(instance, new object[] { data.transitions[0] });
                bool p = (bool)placement.Invoke(instance, new object[] { data.placements[0] });
                Console.WriteLine("{0} {1}", t ? 1 : 0, p ? 1 : 0);
            }
        }
    }
}
