# Bundled fonts

The studio loads nothing remote, so its two typefaces ship here. Both are under the
SIL Open Font License 1.1; each license sits next to its files.

| File | Font | Source | License |
|---|---|---|---|
| `Inter-Regular-latin.woff2`, `Inter-Medium-latin.woff2` | Inter 4.1, weights 400 and 500 | [rsms/inter v4.1](https://github.com/rsms/inter/releases/tag/v4.1) `web/Inter-*.woff2`, subset to Latin-1 + common punctuation with `pyftsubset` | SIL OFL 1.1, `Inter-OFL.txt` |
| `IBMPlexMono-Regular-Latin1.woff2` | IBM Plex Mono 2.5.0, weight 400 | [IBM/plex `@ibm/plex-mono@2.5.0`](https://github.com/IBM/plex/releases/tag/%40ibm%2Fplex-mono%402.5.0) `fonts/split/woff2/`, unmodified | SIL OFL 1.1 (Reserved Font Name "Plex"), `IBMPlexMono-OFL.txt` |

Inter subset range (the same as Plex's Latin1 split):
`U+0020-007E, U+00A0-00FF, U+0131, U+0152-0153, U+02C6, U+02DA, U+02DC, U+2013-2014, U+2018-201A,
U+201C-201E, U+2020-2022, U+2026, U+2030, U+2039-203A, U+2044, U+20AC, U+2122, U+2212, U+FB01-FB02`,
layout features `kern liga calt tnum case`. Characters outside it fall back to the system font.
