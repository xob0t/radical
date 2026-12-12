# Radical / Raster identity guidelines

![Radical in Cobalt and Signal](assets/applications/social-1280x640.png)

**Edition 01** · [Standalone guide](guidelines.pdf) · [Overview](overview.png) · [Production assets](assets/)

Start with the **horizontal logo**. Use [Cobalt and Ink](assets/logos/light/raster-horizontal-light.svg) on a light page or [Signal and Paper](assets/logos/dark/raster-horizontal-dark.svg) on a dark one. For a browser tab or launcher, use the [fitted R](assets/icons/favicon/favicon.ico).

Raster takes its shape from the cells in a sprite. The R climbs ten rows and leans one cell right for every four rows up. The leg runs down in square steps and lands flat. The A, D and C share the same shoulder steps. The initial R also serves as the icon, so the name reads only once.

## 1. Choose a format

| Format | Best use | Minimum width | Transparent PNG |
| --- | --- | ---: | ---: |
| [Horizontal](assets/logos/light/raster-horizontal-light.svg) | Primary two-tone logo for headers, release cards and wide displays | 136 px | 2720 × 400 |
| [Stacked](assets/logos/light/raster-stacked-light.svg) | A large R above the name when height is available | 160 px | 1360 × 800 |
| [Mark](assets/logos/light/raster-mark-light.svg) | Standalone R for a compact space where Radical is already identified | 24 px | 1200 × 1000 |
| [Wordmark](assets/logos/light/raster-wordmark-light.svg) | Full name in one ink for credits, footers or a quieter treatment | 136 px | 2720 × 400 |
| [Fitted icon](assets/icons/app/app-16.png) | Square artwork for launchers and browser tabs | 16 px | Seven sizes |

These are recommended display widths in CSS pixels. At 136 px, a step in the horizontal logo is two pixels tall. Below that width use the R alone. For a 16 px slot use the supplied 16 px drawing.

### Clear space

![Spacing diagram showing one R height H and a margin X on all sides](assets/reference/spacing.png)

Measure **H** from the top to the bottom of the R. Leave **X = 0.3 H** clear on every side, equal to three steps. At 340 px wide the horizontal logo is 50 px high and needs 15 px of clear space. For the stack, measure the large R. For the wordmark, use the cap height.

The SVG and transparent PNG canvases are tight. Add the clear space in the layout. The finished headers, app tiles, avatar and favicons have their own padding.

## 2. Match the background

| Files | Background | R | Name |
| --- | --- | --- | --- |
| [Light](assets/logos/light/) | Paper or Mist | Cobalt | Ink |
| [Dark](assets/logos/dark/) | Ink or Cobalt | Signal | Paper |
| [Black](assets/logos/black/) | White | Black | Black |
| [White](assets/logos/white/) | Black | White | White |

Both the stacked and horizontal logos use the accent R. A wordmark uses the name colour throughout. In black or white it shares the horizontal logo’s exact outline. Choose the artwork by the surface touching it, even when the rest of the page uses another theme.

On a photo, game screenshot or moving scene, put the entire logo and its clear space on an opaque Ink or Paper panel. Move the panel away from faces, subtitles and game controls. The abstract scene below illustrates the placement.

![A low-contrast example beside a protected logo, followed by stretched, recoloured and duplicated versions](assets/reference/placement.png)

- Scale proportionally. Keep the lean, steps and gaps intact.
- Use the supplied colour pairs. Signal disappears against Paper.
- Avoid an extra R to the left of the horizontal logo. Use the stacked master for a large symbol above the name.
- Keep shadows, outlines and decorative shapes outside the clear space. Leave the letterforms flat.

## 3. Colour system

Use sRGB. Cobalt is the primary colour. Signal is a secondary accent reserved for dark fields. The lighter steps in the finished applications are decorative.

| Colour | Hex | RGB | Light mode | Dark mode |
| --- | --- | --- | --- | --- |
| Cobalt | `#283DCC` | 40, 61, 204 | Mark and links | Solid icon and social background |
| Signal | `#FFDA36` | 255, 218, 54 | On Cobalt panels only | Mark and links |
| Ink | `#101630` | 16, 22, 48 | Body and headings | Main surface |
| Paper | `#FFFFFF` | 255, 255, 255 | Main surface | Body and headings |
| Mist | `#F3F5FF` | 243, 245, 255 | Inset panels | Alternative body text on Ink |
| Slate | `#53607B` | 83, 96, 123 | Supporting text | Avoid on Ink |
| Cloud | `#B7C3E2` | 183, 195, 226 | Decorative dividers | Supporting text on Ink |
| Black | `#000000` | 0, 0, 0 | Single-ink artwork | Field for the white version |

### Contrast

Each number compares one foreground with the solid background named in the first column. Ratios use linearised sRGB relative luminance, with 0.05 added to each luminance before division. Values are rounded to two decimals after calculation.

| Background | R and links | Name and body | Supporting text |
| --- | --- | --- | --- |
| Paper | Cobalt 7.99:1 | Ink 17.80:1 | Slate 6.31:1 |
| Mist | Cobalt 7.35:1 | Ink 16.38:1 | Slate 5.81:1 |
| Ink | Signal 13.00:1 | Paper 17.80:1 | Cloud 10.10:1 |
| Cobalt | Signal 5.83:1 | Paper 7.99:1 | Paper 7.99:1 |
| Black or white | Opposite ink 21:1 | Opposite ink 21:1 | Opposite ink 21:1 |

All listed text pairs meet WCAG 2.2 AA for normal text. [WCAG 1.4.3](https://www.w3.org/WAI/WCAG22/Understanding/contrast-minimum.html) requires 4.5:1 for normal text and 3:1 for large text, starting at 18 pt regular or 14 pt bold. Logo text is exempt. The Raster system voluntarily targets at least 4.5:1 for every logo colour against its background. Avoid Signal on Paper (1.37:1) and Cobalt on Ink (2.23:1).

Give meaningful controls and graphics at least [3:1 against adjacent colours](https://www.w3.org/WAI/WCAG22/Understanding/non-text-contrast.html). Underline links in body copy. Cloud on Paper is suitable for decoration only. Mist text on Ink measures 16.38:1.

## 4. Typography

![Type sample with a build-notes label, heading, body copy and a command](assets/reference/type.png)

Use the custom Raster lettering only in the supplied logos. Write **Radical** in sentence text. Use sentence case for headings and keep body text upright.

| Role | Family | Weight | Size / line height | Example |
| --- | --- | ---: | --- | --- |
| Page title | [Space Grotesk](https://github.com/floriankarsten/space-grotesk) | 700 | 40 / 44 px | Running a game |
| Section heading | Space Grotesk | 700 | 28 / 34 px | Game files |
| Body | [Source Sans 3](https://github.com/adobe-fonts/source-sans) | 400 | 18 / 27 px | Radical loads the files in the game folder. |
| Emphasis | Source Sans 3 | 600 | 18 / 27 px | Build notes |
| Code and labels | [IBM Plex Mono](https://github.com/IBM/plex) | 500 | 15 / 22 px | `radical --help` |

All three families are available under the SIL Open Font License 1.1. Keep the notices with redistributed fonts. Use system sans-serif and monospace as fallbacks. On GitHub, let repository text inherit the reader’s own type settings.

## 5. Applications

### GitHub README

![Light repository header](assets/applications/readme-light.png)
![Dark repository header](assets/applications/readme-dark.png)

Place the two 1600 × 352 PNGs beside the README and insert the [theme-aware example](assets/applications/readme-example.md). Adjust the paths if the images live elsewhere. The solid fields preserve contrast in either theme. Keep the project description below the image as selectable text.

```html
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/applications/readme-dark.png">
  <img src="assets/applications/readme-light.png" alt="Radical" width="800">
</picture>
```

The example above assumes the same folder structure as this guide. Use `alt="Radical"` for an identifying image and `alt=""` when the adjacent heading already names the project.

### Social card and avatar

Use the [1280 × 640 social preview](assets/applications/social-1280x640.png) for repository links. Keep the centred name and description in frame. Only the decorative corner steps should crop. The [1024 × 1024 GitHub avatar](assets/applications/github-avatar.png) leaves space for a circular mask. The R occupies 64% of its width.

### Favicons and app icons

![App icons at five sample sizes](assets/reference/icons.png)

Use the [favicon set](assets/icons/favicon/) for browser tabs and bookmarks and the [app set](assets/icons/app/) for launchers. Both include 16, 32, 48, 64, 128, 256 and 512 px PNGs. The 16 and 32 px drawings align with whole pixels. At 48 px and larger the app tile leaves more room for system masks. Keep the corners square in source files.

The [favicon ICO](assets/icons/favicon/favicon.ico) and [app ICO](assets/icons/app/app.ico) each contain six sizes through 256 px. Use the separate 512 px PNG when a larger image is needed.

## 6. Production handoff

The four logo folders follow `assets/logos/{mode}/raster-{format}-{mode}.{svg,png}`. SVG paths are outlined and self-contained. No font installation is needed for the logo files or PDF. Use an SVG in scalable layouts and the exact-size PNG for a fixed slot.

Before publishing, check the chosen mode on its final surface, inspect the smallest displayed size, and confirm the crop and alt text. The [overview](overview.png) gives a quick visual check against the master artwork.
