// Minimal HorizontalLayoutGroup-like MonoBehaviour on a RectTransform: marks dirty in OnTransformChildrenChanged
// and lays out active children horizontally on Canvas.willRenderCanvases (like uGUI's LayoutGroup + LayoutRebuilder).
using UnityEngine;

namespace RadicalConformance
{
    public class TransformChildrenLayout : MonoBehaviour
    {
        public float itemWidth = 40f;
        public float spacing = 10f;
        bool _dirty;

        void OnEnable()
        {
            Canvas.willRenderCanvases += Rebuild;
            _dirty = true;
        }

        void OnDisable()
        {
            Canvas.willRenderCanvases -= Rebuild;
        }

        void OnTransformChildrenChanged()
        {
            _dirty = true;
        }

        void Rebuild()
        {
            if (!_dirty) return;
            _dirty = false;
            int slot = 0;
            for (int i = 0; i < transform.childCount; i++)
            {
                var rt = transform.GetChild(i) as RectTransform;
                if (rt == null || !rt.gameObject.activeInHierarchy) continue;
                rt.anchoredPosition = new Vector2(slot * (itemWidth + spacing), 0f);
                slot++;
            }
        }
    }
}
