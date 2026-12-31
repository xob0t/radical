using UnityEngine;
using UnityEngine.EventSystems;
using UnityEngine.UI;

namespace RadicalConformance
{
    [ConformanceProbe("integration-menu")]
    public class InventoryMenuProbe : Probe
    {
        int equipped = -1, clicks;

        static RectTransform Panel(string name, Transform parent, float width)
        {
            var r = (RectTransform)new GameObject(name, typeof(RectTransform)).transform;
            r.SetParent(parent, false);
            r.sizeDelta = new Vector2(width, 40);
            return r;
        }

        Button Slot(Transform parent, int index)
        {
            var r = Panel("slot" + index, parent, 40);
            var image = r.gameObject.AddComponent<Image>();
            var button = r.gameObject.AddComponent<Button>();
            button.targetGraphic = image;
            button.transition = Selectable.Transition.None;
            button.onClick.AddListener(() => { equipped = index; clicks++; });
            return button;
        }

        void Log(string action, EventSystem events)
        {
            var selected = events.currentSelectedGameObject;
            Conf.Line(action + " selected=" + (selected ? selected.name : "none") +
                      " equipped=" + equipped + " clicks=" + clicks);
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            var events = new GameObject("events").AddComponent<EventSystem>();
            var canvas = Panel("inventory", transform, 100).gameObject.AddComponent<Canvas>();
            canvas.renderMode = RenderMode.ScreenSpaceOverlay;
            var viewport = Panel("viewport", canvas.transform, 88);
            var mask = viewport.gameObject.AddComponent<RectMask2D>();
            var layout = viewport.gameObject.AddComponent<HorizontalLayoutGroup>();
            layout.childControlWidth = layout.childControlHeight = false;
            layout.childForceExpandWidth = layout.childForceExpandHeight = false;
            layout.spacing = 8;
            Button a = Slot(viewport, 0), b = Slot(viewport, 1);
            LayoutRebuilder.ForceRebuildLayoutImmediate(viewport);
            Canvas.ForceUpdateCanvases();
            Conf.Line("layout x=" + Conf.P(a.transform.localPosition.x) + "," + Conf.P(b.transform.localPosition.x));
            events.SetSelectedGameObject(a.gameObject);
            ExecuteEvents.Execute(a.gameObject, new AxisEventData(events) { moveDir = MoveDirection.Right },
                                  ExecuteEvents.moveHandler);
            Log("move", events);
            ExecuteEvents.Execute(events.currentSelectedGameObject, new BaseEventData(events), ExecuteEvents.submitHandler);
            Log("submit", events);
            var pointer = new PointerEventData(events) { button = PointerEventData.InputButton.Left };
            ExecuteEvents.Execute(a.gameObject, pointer, ExecuteEvents.pointerDownHandler);
            ExecuteEvents.Execute(a.gameObject, pointer, ExecuteEvents.pointerUpHandler);
            ExecuteEvents.Execute(a.gameObject, pointer, ExecuteEvents.pointerClickHandler);
            Log("click", events);
            b.interactable = false;
            ExecuteEvents.Execute(b.gameObject, pointer, ExecuteEvents.pointerClickHandler);
            Log("disabled", events);

            Vector2 left = a.transform.position, right = b.transform.position;
            Conf.Line("inside=" + Conf.B(mask.IsRaycastLocationValid(right, null)));
            viewport.pivot = new Vector2(0, 0.5f);
            viewport.anchoredPosition = new Vector2(-44, 0);
            viewport.sizeDelta = new Vector2(40, 40);
            Canvas.ForceUpdateCanvases();
            Conf.Line("clip left=" + Conf.B(mask.IsRaycastLocationValid(left, null)) +
                      " right=" + Conf.B(mask.IsRaycastLocationValid(right, null)));
            Finish();
        }
    }
}
