// theme.cpp - the theme: the token values of every preset, and the .pdoc round trip over them.
// Neither is an engine's business - a theme_t is data and a theme file is a document - so both
// live here rather than beside a renderer.
//
// An app may extend the theme with tokens of its own (set_theme_fields): a _theme_extension_t
// is that registration reduced to what the round trip needs, so the read and the write know
// nothing about which context they were asked through.

#include "internal.h"
#include <stddef.h> // offsetof: the theme field table
#include <math.h>   // isfinite: a number a theme file sets

namespace pyco
{
    namespace ui
    {
        constexpr uint32_t MAXIMUM_THEME_GROUPS = 16; // distinct `theme <group>` records an app may declare

        // ---- the presets --------------------------------------------------------------------
        // Five presets take their colors from published themes, each under the MIT license, whose
        // notices THIRD-PARTY-NOTICES.txt carries for a binary:
        // - dark and light: VS Code's Dark Modern and Light Modern, and their token colors Dark+ and
        //   Light+ - Copyright (c) 2015 - present Microsoft Corporation (microsoft/vscode);
        // - one_dark: Atom's One Dark - Copyright (c) 2016 GitHub Inc. (atom/atom,
        //   packages/one-dark-syntax) - as the Border theme for Obsidian ships it - Copyright (c)
        //   2022 Akifyss (Akifyss/obsidian-border);
        // - tiniri_dark and tiniri_light: Tiniri - Copyright (c) 2024 Vladislav Gerasimov
        //   (vladstudio/tiniri-obsidian) - as the Baseline theme for Obsidian ships it - Copyright (c)
        //   2026 svnaxis (svnaxis/obsidian-baseline).
        // default_theme's palette, every preset's chart palette, and the values derived below from a
        // preset's own are pyco base's.

        constexpr color_t _rgb(uint32_t rgb, float32_t alpha = 1.0f)
        {
            return {(float32_t)((rgb >> 16) & 255) / 255.0f, (float32_t)((rgb >> 8) & 255) / 255.0f, (float32_t)(rgb & 255) / 255.0f, alpha};
        }

        // A step from one token towards another. The editor group's surfaces are derived this
        // way rather than given colors of their own: a value picked by hand would hold its
        // relationship to one palette and lose it in the next, and every preset here is a
        // different palette.
        constexpr color_t _step(color_t from, color_t to, float32_t amount)
        {
            return {from.r + (to.r - from.r) * amount, from.g + (to.g - from.g) * amount, from.b + (to.b - from.b) * amount, from.a + (to.a - from.a) * amount};
        }

        // ---- code ----------------------------------------------------------------
        // Every preset sets the syntax group: a theme that ships without one draws code in one
        // color, which is not a theme of an editor at all. The values are each palette's own
        // token colors - VS Code's Dark+ and Light+ for the two VS Code themes, One Dark's for
        // One Dark, and the Tiniri palettes' own accents for theirs - and the editor group is
        // filled only where there is no sensible fallback, so a theme file may carry three keys
        // and still read.

        // Markup's colors, each its role's own value in the preset: a heading is the
        // palette's keyword, emphasis its type, strong its constant, a link its function, where
        // a link goes its escape, code its string and a quote its comment - so no hue is invented
        // and each preset stays one palette. Called once each preset's syntax group is set.
        static void _markup_by_role(theme_t *theme)
        {
            theme->syntax.heading = theme->syntax.keyword;
            theme->syntax.emphasis = theme->syntax.type;
            theme->syntax.strong = theme->syntax.constant;
            theme->syntax.link = theme->syntax.function;
            theme->syntax.link_target = theme->syntax.escape;
            theme->syntax.code = theme->syntax.string;
            theme->syntax.quote = theme->syntax.comment;
        }

        // The editor group's surfaces and marks, from the tokens a preset has already set: the
        // gutter's ground, a wash over the caret's line, the find highlights and the whitespace
        // dots are the same shape in every theme, only their contrast differs.
        // The chart group. The palette is picked in OKLCH against each preset's own plot
        // ground and **measured**, not eyeballed - `table_stripe` is the cautionary tale: a few
        // percent off the page background read correctly on every preset except default_theme,
        // whose surface is darker than its background, where a striped row came out above
        // surface_hovered. Twelve series colors have twelve chances to make that mistake, so
        // test_ui_chart_theme asserts the contrast against the ground and the perceptual distance
        // between every pair, per preset, as numbers.
        //
        // The hue order is Tableau 10's - the most widely validated categorical order there is,
        // blue and orange first because that is the most color-vision-safe pair there is and the
        // pair a two-series chart gets - with its muddy brown and its grey dropped, since neither
        // reads as a series on a grey ground, and cyan, magenta, lime and violet in their place.
        // The lightness of each entry is tuned per preset inside a narrow band: enough variation
        // to give a dichromat a second cue, not enough to put a near-white beside a neon.
        static void _chart_marks(theme_t *theme, theme_preset_t preset)
        {
            static const uint32_t PALETTE_DARK[CHART_PALETTE_SIZE] = {0x77B9FF, 0xF7973F, 0xFFB4B0, 0x00E8DF, 0x6EC063, 0xECC73F, 0xD976C0, 0xFF8E9B, 0x00C3C3, 0xEA8EE2, 0xA8DD6D, 0x8A9AFF};
            static const uint32_t PALETTE_DEFAULT[CHART_PALETTE_SIZE] = {0x77B9FF, 0xE18429, 0xFFB4B0, 0x00E8DF, 0x81D376, 0xD6B224, 0xD877C0, 0xEC7383, 0x00C3C3, 0xE98FE1, 0xAADE70, 0x8A9AFF};
            static const uint32_t PALETTE_ONE_DARK[CHART_PALETTE_SIZE] = {0x77B9FF, 0xE0852C, 0xFFB4B0, 0x00E8DF, 0x72C166, 0xECC846, 0xD777BF, 0xFF909D, 0x00C3C3, 0xE890E1, 0xAADE72, 0x8A9AFF};
            static const uint32_t PALETTE_LIGHT[CHART_PALETTE_SIZE] = {0x0065B4, 0xA45900, 0xC84448, 0x00837D, 0x147900, 0xA08300, 0x993083, 0xD75268, 0x009394, 0xA5459F, 0x5F9200, 0x5863D1};
            static const uint32_t PALETTE_TINIRI_DARK[CHART_PALETTE_SIZE] = {0x84BFFF, 0xF5AF76, 0xFFB1AD, 0x6FE8E0, 0x92CC89, 0xC0A751, 0xD189BD, 0xE38993, 0x5BD8D8, 0xDB9AD5, 0xB9E092, 0xC3CEFF};
            static const uint32_t PALETTE_TINIRI_LIGHT[CHART_PALETTE_SIZE] = {0x3A7ABC, 0x934F00, 0xC26361, 0x00A19B, 0x45833C, 0xA5891D, 0x8E457D, 0x9C414E, 0x009090, 0x985493, 0x719844, 0x5560AD};

            const uint32_t *palette = PALETTE_DEFAULT;
            uint32_t sequential_low = 0x22375E;
            uint32_t sequential_high = 0xFDDC5B;
            uint32_t diverging_low = 0x589AED;
            uint32_t diverging_middle = 0x6D7277;
            uint32_t diverging_high = 0xE6705F;
            switch (preset)
            {
            case theme_preset_t::dark:
                palette = PALETTE_DARK;
                break;
            case theme_preset_t::one_dark:
                palette = PALETTE_ONE_DARK;
                break;
            case theme_preset_t::light:
                palette = PALETTE_LIGHT;
                sequential_low = 0xD1E7FF;
                sequential_high = 0x1351A6;
                diverging_low = 0x1F68BC;
                diverging_middle = 0xE5E8EC;
                diverging_high = 0xB33830;
                break;
            case theme_preset_t::tiniri_dark:
                palette = PALETTE_TINIRI_DARK;
                sequential_low = 0x083F48;
                sequential_high = 0xF5DE87;
                diverging_low = 0x67A5D9;
                diverging_middle = 0x7D7A75;
                diverging_high = 0xD88669;
                break;
            case theme_preset_t::tiniri_light:
                palette = PALETTE_TINIRI_LIGHT;
                sequential_low = 0xCEEFF1;
                sequential_high = 0x006770;
                diverging_low = 0x2176A8;
                diverging_middle = 0xEDEBE7;
                diverging_high = 0xA9513C;
                break;
            case theme_preset_t::default_theme:
            default:
                break;
            }
            for (uint32_t index = 0; index < CHART_PALETTE_SIZE; index++)
            {
                theme->chart.series[index] = _rgb(palette[index]);
            }
            theme->chart.sequential_low = _rgb(sequential_low);
            theme->chart.sequential_high = _rgb(sequential_high);
            theme->chart.diverging_low = _rgb(diverging_low);
            theme->chart.diverging_middle = _rgb(diverging_middle);
            theme->chart.diverging_high = _rgb(diverging_high);
            // plot_background, grid, axis, axis_label, axis_title, crosshair and brush are left
            // unset on every preset: each falls back to a token that is already right - the page
            // background, `border` (never `divider`), `text_muted`, `text`, and `selection` faded.
            // A preset that wants a plot on its own surface sets plot_background and nothing else.
        }

        static void _editor_marks(theme_t *theme)
        {
            // The gutter's ground, **halfway between the code's and the chrome's**. Left to its
            // fallback it was `background_recessed`, which is the chrome strips' color, so the
            // gutter read as part of the window frame that the text happened to start after
            // rather than as the margin of the text - and on the Default preset that value is
            // shared with `divider`, `button_surface` and `surface_active`, which is a crowded
            // thing for a whole column to sit on. The page's own color is no good either: a
            // gutter the color of the code is not a column at all, and the line numbers have
            // nothing to stand on. Halfway separates the two without breaking the view into two
            // surfaces, and it is derived rather than picked so it holds in all six palettes.
            theme->editor.gutter = _step(theme->editor.background.a > 0.0f ? theme->editor.background : theme->background, theme->background_recessed, 0.5f);
            theme->editor.current_line = theme->light ? _rgb(0x000000, 0.04f) : _rgb(0xFFFFFF, 0.04f);
            theme->editor.whitespace = theme->text_disabled;
            theme->editor.bracket_match = theme->surface_active;
            theme->editor.find_match = _rgb(0xEAB308, theme->light ? 0.30f : 0.24f);   // amber, the same in both: a find highlight is a marker pen
            theme->editor.find_current = _rgb(0xF97316, theme->light ? 0.45f : 0.38f); // the one the person is on, warmer and stronger
            // The word the caret is in, wherever else it appears: neutral and quiet on purpose.
            // It is on the screen whenever a caret is in a word - which is nearly always - so it
            // has to read as texture rather than as a mark, and it must never be mistaken for a
            // find highlight, which is why it is grey where those are amber.
            theme->editor.word_highlight = _rgb(0x808080, theme->light ? 0.20f : 0.22f);
        }

        // The data grid's stripe, and the one token of its group a preset must not be left to work
        // out for itself. **A stripe is measured against the surface the rows sit on, never
        // against the page** - which is the exact mistake `table_stripe` shipped with on
        // default_theme, where it landed above `surface_hovered` and a striped row read as more
        // hovered than a hovered one. Writing it as a translucent wash rather than as a color
        // makes that unrepeatable by construction: it is *relative to whatever ground it is drawn
        // over*, so a grid on a raised surface, in a dialog or under a skin gets a stripe of the
        // same weight without anyone choosing a second value. Every other token of the group has
        // a fallback the component resolves, so a preset that says nothing about grids still
        // draws one properly.
        static void _grid_marks(theme_t *theme)
        {
            theme->grid.stripe = theme->light ? _rgb(0x000000, 0.035f) : _rgb(0xFFFFFF, 0.035f);
        }

        // VS Code "Dark Modern" (the default dark theme since 1.78) as the base - chrome (title
        // bars, tabs) #181818, inputs #313131, text #CCCCCC, editor selection #264F78 - with
        // the controls kept neutral: grey buttons, sliders, headers and grips.
        // The #0078D4 accent goes to primary actions, the tab overline, links and focus.
        static theme_t _tokens_dark()
        {
            theme_t theme = {};
            // Light or dark, said once per preset beside its page: the editor's and the grid's marks
            // below read it, and so does every app that picks a color of its own by it.
            theme.light = false;
            theme.background = _rgb(0x212121);
            theme.background_recessed = _rgb(0x181818);
            theme.toolbar_background = _rgb(0x212121); // background's value: an in-content bar blends into the pane it sits on
            theme.table_stripe = _rgb(0x262626);       // a few percent off the page background: scannable, never loud
            theme.background_raised = _rgb(0x202020);  // editorWidget.background
            theme.surface = _rgb(0x313131);            // input.background, checkbox.background
            theme.surface_hovered = _rgb(0x3C3C3C);
            theme.surface_active = _rgb(0x464646);
            theme.border = _rgb(0x454545);  // editorWidget.border
            theme.divider = _rgb(0x181818); // background_recessed's value: the splitter melts into the chrome strips
            theme.text = _rgb(0xCCCCCC);
            theme.text_muted = _rgb(0x9D9D9D); // descriptionForeground
            theme.text_disabled = _rgb(0x6A6A6A);
            // Monochrome: the accent is a light grey and primary buttons invert (dark label on
            // a light fill), which gives the "one main action" hierarchy that color usually
            // carries. Godot's editor theme is the reference for the neutral greys - its
            // default base is a flat #292929 with no blue cast. Only the semantic roles below
            // stay colored, because they carry meaning rather than style.
            // Secondary is the light button, primary the dark one. The accent stays a mid grey
            // rather than going darker still: it also fills on-toggles and accent badges, and
            // anything near `surface` would make an on toggle indistinguishable from an off one.
            theme.button_surface = _rgb(0xCFCFCF);
            theme.button_surface_hovered = _rgb(0xE6E6E6);
            theme.button_surface_active = _rgb(0xB2B2B2);
            theme.text_on_button_surface = _rgb(0x1A1A1A);
            theme.text_on_accent = _rgb(0xF2F2F2);
            theme.text_on_danger = _rgb(0xFFFFFF);
            theme.accent = _rgb(0x5A5A5A);
            theme.accent_hovered = _rgb(0x6B6B6B);
            theme.accent_active = _rgb(0x4A4A4A);
            theme.danger = _rgb(0xC42B1C);
            theme.danger_hovered = _rgb(0xAD2618);
            theme.danger_active = _rgb(0x962114);
            theme.success = _rgb(0x2EA043);
            theme.warning = _rgb(0xCCA700);
            theme.error = _rgb(0xF14C4C);
            theme.link = _rgb(0xF0F0F0); // brighter than body text; the underline carries it
            // The change bar's green, blue and red (VS Code Dark Modern's own gutter): drawn only where a view lists a live change source.
            theme.editor.change_added = _rgb(0x2EA043);
            theme.editor.change_modified = _rgb(0x0078D4);
            theme.editor.change_removed = _rgb(0xF85149);
            theme.focus_ring = _rgb(0xC8C8C8);
            // A selection has to read as a filled block over the *input* surface as well as over
            // the page - most selected text is in a field - so it takes the accent's value rather
            // than a grey a dozen values off `surface`, which is invisible in an input.
            theme.selection = _rgb(0x5A5A5A);          // accent's value: this preset is monochrome by design
            theme.selection_inactive = _rgb(0x404040); // a grey under it, as monochrome as it is
            theme.guide = _rgb(0xA594F9, 0.20f);       // a soft violet, translucent: chosen by eye on the canvas
            theme.shadow = _rgb(0x000000, 0.35f);
            theme.corner_radius = 4.0f;
            theme.corner_radius_large = 6.0f;
            theme.border_width = 0.0f;            // flat controls, VS Code style; a theme can bring borders back
            theme.focus_ring_width = 2.0f;        // the keyboard's ring, in `focus_ring`. Drawn for keyboard focus only, so it costs a mouse user nothing
            theme.control_height = 32.0f;         // the master control metric: see the note on theme_t
            theme.toolbar_compact_height = 30.0f; // the compact toolbar's one height: bar and button
            theme.padding_x = 10.0f;
            theme.spacing_x = 8.0f;
            theme.spacing_y = 6.0f;
            // Dark+, the token colors VS Code's own dark theme uses
            theme.syntax.keyword = _rgb(0x569CD6);
            theme.syntax.type = _rgb(0x4EC9B0);
            theme.syntax.function = _rgb(0xDCDCAA);
            theme.syntax.variable = _rgb(0x9CDCFE);
            theme.syntax.field = _rgb(0x9CDCFE);
            theme.syntax.constant = _rgb(0x4FC1FF);
            theme.syntax.number = _rgb(0xB5CEA8);
            theme.syntax.string = _rgb(0xCE9178);
            theme.syntax.escape = _rgb(0xD7BA7D);
            theme.syntax.comment = _rgb(0x6A9955);
            theme.syntax.operator_token = _rgb(0xD4D4D4);
            theme.syntax.punctuation = _rgb(0xCCCCCC);
            theme.syntax.preprocessor = _rgb(0xC586C0);
            theme.syntax.attribute = _rgb(0xDCDCAA);
            theme.syntax.error = theme.error;
            _markup_by_role(&theme);
            _editor_marks(&theme);
            _grid_marks(&theme);
            _chart_marks(&theme, theme_preset_t::dark);
            return theme;
        }

        // The "Light Modern" twin. Controls sit a step below the white window so they read
        // without leaning on borders alone.
        static theme_t _tokens_light()
        {
            theme_t theme = _tokens_dark(); // the metrics; every color is overwritten
            theme.light = true;
            theme.background = _rgb(0xFFFFFF);
            theme.background_recessed = _rgb(0xF8F8F8);
            theme.toolbar_background = _rgb(0xFFFFFF); // background's value: an in-content bar blends into the pane it sits on
            theme.table_stripe = _rgb(0xF6F6F6);       // a few percent off the page background: scannable, never loud
            theme.background_raised = _rgb(0xFFFFFF);
            theme.surface = _rgb(0xEFEFEF);
            theme.surface_hovered = _rgb(0xE5E5E5);
            theme.surface_active = _rgb(0xDADADA);
            theme.border = _rgb(0xCECECE);
            theme.divider = _rgb(0xF8F8F8);       // background_recessed's value: the splitter melts into the chrome strips
            theme.chrome_border = _rgb(0xCECECE); // border's value: light chrome draws its content-facing edges
            theme.text = _rgb(0x3B3B3B);
            theme.text_muted = _rgb(0x616161);
            theme.text_disabled = _rgb(0xA5A5A5);
            theme.button_surface = theme.surface; // a plain button reads like the input surface here
            theme.button_surface_hovered = theme.surface_hovered;
            theme.button_surface_active = theme.surface_active;
            theme.text_on_button_surface = theme.text;
            theme.text_on_accent = _rgb(0xFFFFFF);
            theme.text_on_danger = _rgb(0xFFFFFF);
            theme.accent = _rgb(0x005FB8);
            theme.accent_hovered = _rgb(0x0258A8);
            theme.accent_active = _rgb(0x024E92);
            theme.danger = _rgb(0xC42B1C);
            theme.danger_hovered = _rgb(0xAD2618);
            theme.danger_active = _rgb(0x962114);
            theme.success = _rgb(0x1A7F37);
            theme.warning = _rgb(0xBF8803);
            theme.error = _rgb(0xCD3131);
            theme.link = _rgb(0x005FB8);
            // The change bar's green, blue and red (Light Modern's own gutter; the blue is this theme's link): drawn only where a view lists a live change source.
            theme.editor.change_added = _rgb(0x2EA043);
            theme.editor.change_modified = _rgb(0x005FB8);
            theme.editor.change_removed = _rgb(0xF85149);
            theme.focus_ring = _rgb(0x005FB8);
            theme.selection = _rgb(0xADD6FF);
            theme.selection_inactive = _rgb(0xDCDCDC); // macOS's unemphasised selection, light
            theme.guide = _rgb(0x6E56CF, 0.20f);       // a deep violet, translucent: chosen by eye on the canvas
            theme.shadow = _rgb(0x000000, 0.15f);
            // Light+, the twin of Dark+ above
            theme.syntax.keyword = _rgb(0x0000FF);
            theme.syntax.type = _rgb(0x267F99);
            theme.syntax.function = _rgb(0x795E26);
            theme.syntax.variable = _rgb(0x001080);
            theme.syntax.field = _rgb(0x001080);
            theme.syntax.constant = _rgb(0x0070C1);
            theme.syntax.number = _rgb(0x098658);
            theme.syntax.string = _rgb(0xA31515);
            theme.syntax.escape = _rgb(0xEE0000);
            theme.syntax.comment = _rgb(0x008000);
            theme.syntax.operator_token = _rgb(0x000000);
            theme.syntax.punctuation = _rgb(0x383838);
            theme.syntax.preprocessor = _rgb(0xAF00DB);
            theme.syntax.attribute = _rgb(0x795E26);
            theme.syntax.error = theme.error;
            _markup_by_role(&theme);
            _editor_marks(&theme);
            _grid_marks(&theme);
            _chart_marks(&theme, theme_preset_t::light);
            return theme;
        }

        // ---- themes ported from Obsidian ------------------------------------------------
        // Three community themes, ported token for token from their published palettes (the
        // color roles line up almost one to one - Obsidian's background-primary / secondary,
        // interactive-normal / hover, text-normal / muted / faint, and the accent). Metrics
        // come from each theme's own settings where it states them.

        // Atom's One Dark, as the Border theme ships it (presets/One-dark.json).
        static theme_t _tokens_one_dark()
        {
            theme_t theme = _tokens_dark(); // metrics; every color below is overwritten
            theme.light = false;
            theme.background = _rgb(0x282C34);          // background-primary
            theme.background_recessed = _rgb(0x21252B); // background-secondary
            theme.toolbar_background = _rgb(0x282C34);  // background's value: an in-content bar blends into the pane it sits on
            theme.table_stripe = _rgb(0x2D3139);        // a few percent off the page background: scannable, never loud
            // **A raised layer stands on the page's own color here**, as a modal does in Obsidian
            // (background-primary) and as Default and Light have it: its `border` and its shadow
            // are what separate it. It was background-tertiary - which is also what a control at
            // rest is filled with, so on every popup, menu and dialog a field had no plate and a
            // plain button was its bare word (seen on the game family's flat panel,
            // which is one more raised ground with controls on it).
            theme.background_raised = _rgb(0x282C34); // background-primary
            theme.surface = _rgb(0x333842);           // background-tertiary
            // Halfway from rest to pressed, about where every other preset has its hover (between
            // 47 and 56 hundredths of the way). At 0x3E4451 it stood a hundredth from
            // `surface_active` - a pressed control, a selected row, not to be told from one the
            // pointer was merely over.
            theme.surface_hovered = _rgb(0x393F4B);
            theme.surface_active = _rgb(0x404754); // background-activated-tab-header
            theme.border = _rgb(0x404754);
            theme.divider = _rgb(0x21252B);    // background_recessed's value: the splitter melts into the chrome strips
            theme.text = _rgb(0xABB2BF);       // text-normal
            theme.text_muted = _rgb(0x7F848E); // text-muted
            theme.text_disabled = _rgb(0x5C6370);
            theme.button_surface = theme.surface; // a plain button reads like the input surface here
            theme.button_surface_hovered = theme.surface_hovered;
            theme.button_surface_active = theme.surface_active;
            theme.text_on_button_surface = theme.text;
            theme.text_on_accent = _rgb(0xFFFFFF);
            theme.text_on_danger = _rgb(0xFFFFFF);
            theme.accent = _rgb(0x528BFF); // accent-dark
            // **Toward the pressed color, not away from it**: this accent is bright and the words
            // on it are white, so the lighter hover it had (0x6C9DFF) left them at 2.66 against the
            // 3 every preset is held to. Halfway from rest to pressed, as the control fill above -
            // and near where Light's hover, the one accent that always darkened, stands.
            theme.accent_hovered = _rgb(0x4880F3);
            theme.accent_active = _rgb(0x3E76E8);
            theme.danger = _rgb(0xBE5046); // color-red
            theme.danger_hovered = _rgb(0xD16054);
            theme.danger_active = _rgb(0xA5433B);
            theme.success = _rgb(0x98C379); // color-green
            theme.warning = _rgb(0xE5C07B); // color-yellow
            theme.error = _rgb(0xE06C75);   // color-pink
            theme.link = _rgb(0x61AFEF);    // color-blue
            // The change bar's green, blue and red (One Dark's green, blue and red): drawn only where a view lists a live change source.
            theme.editor.change_added = _rgb(0x98C379);
            theme.editor.change_modified = _rgb(0x61AFEF);
            theme.editor.change_removed = _rgb(0xE06C75);
            // The text's own color, translucent - not the accent's blue (something tamer, a
            // translucent color that does not distract): a focused field's edge is this, and on this flat,
            // quiet palette a saturated outline was the loudest thing in a window. Lighter than `border` over any of the
            // preset's grounds, so the ring still says where the keyboard is.
            theme.focus_ring = _rgb(0xABB2BF, 0.4f);
            theme.selection = _rgb(0x3E4451);
            theme.selection_inactive = _rgb(0x3A3F4B); // the palette's own inactive selection
            theme.guide = _rgb(0xA594F9, 0.20f);       // a soft violet, translucent: chosen by eye on the canvas
            theme.shadow = _rgb(0x000000, 0.4f);
            // One Dark's own token colors
            theme.syntax.keyword = _rgb(0xC678DD);
            theme.syntax.type = _rgb(0xE5C07B);
            theme.syntax.function = _rgb(0x61AFEF);
            theme.syntax.variable = _rgb(0xE06C75);
            theme.syntax.field = _rgb(0xE06C75);
            theme.syntax.constant = _rgb(0xD19A66);
            theme.syntax.number = _rgb(0xD19A66);
            theme.syntax.string = _rgb(0x98C379);
            theme.syntax.escape = _rgb(0x56B6C2);
            theme.syntax.comment = _rgb(0x5C6370);
            theme.syntax.operator_token = _rgb(0x56B6C2);
            theme.syntax.punctuation = _rgb(0xABB2BF);
            theme.syntax.preprocessor = _rgb(0xC678DD);
            theme.syntax.attribute = _rgb(0xE5C07B);
            theme.syntax.error = theme.error;
            _markup_by_role(&theme);
            _editor_marks(&theme);
            _grid_marks(&theme);
            _chart_marks(&theme, theme_preset_t::one_dark);
            return theme;
        }

        // Tiniri, from the Baseline theme: warm greys, a muted teal accent, brick red for
        // destructive work.
        static theme_t _tokens_tiniri_dark()
        {
            theme_t theme = _tokens_dark();
            theme.light = false;
            theme.background = _rgb(0x1F2122);          // background-primary
            theme.background_recessed = _rgb(0x1B1D1E); // background-secondary
            theme.toolbar_background = _rgb(0x1F2122);  // background's value: an in-content bar blends into the pane it sits on
            theme.table_stripe = _rgb(0x242627);        // a few percent off the page background: scannable, never loud
            theme.background_raised = _rgb(0x26292A);
            theme.surface = _rgb(0x353A42);         // interactive-normal
            theme.surface_hovered = _rgb(0x3F444D); // interactive-hover
            theme.surface_active = _rgb(0x4A505A);
            theme.border = _rgb(0x3F444D);
            theme.divider = _rgb(0x1B1D1E);       // background_recessed's value: the splitter melts into the chrome strips
            theme.chrome_border = _rgb(0x3F444D); // border's value: Tiniri draws its chrome edges, dark as it is
            theme.text = _rgb(0xDBD3CA);          // text-normal
            theme.text_muted = _rgb(0x938A80);    // text-muted
            theme.text_disabled = _rgb(0x6B645C);
            theme.button_surface = theme.surface; // a plain button reads like the input surface here
            theme.button_surface_hovered = theme.surface_hovered;
            theme.button_surface_active = theme.surface_active;
            theme.text_on_button_surface = theme.text;
            theme.text_on_accent = _rgb(0xDBD3CA); // text-on-accent
            theme.text_on_danger = _rgb(0xDBD3CA); // the theme's cream, like text-on-accent: it is a light-on-dark theme
            theme.accent = _rgb(0x314F52);         // interactive-accent
            theme.accent_hovered = _rgb(0x39595C); // interactive-accent-hover
            theme.accent_active = _rgb(0x2A4548);
            theme.danger = _rgb(0xAD514C); // text-accent
            // Toward the pressed color, as One Dark's accent: the hover it had (0xE07575) was a
            // light red under cream words - 2.03, the worst pair any preset held. Halfway from
            // rest to pressed.
            theme.danger_hovered = _rgb(0x9E4945);
            theme.danger_active = _rgb(0x8F423E);
            theme.success = _rgb(0xAAC2AE); // text-success
            theme.warning = _rgb(0xF5A571); // text-warning
            theme.error = _rgb(0xF5A571);   // text-error
            theme.link = _rgb(0x68A0A0);    // color-blue
            // The change bar's green, blue and red (Tiniri's text-success, color-blue and text-accent - its text-error is orange): drawn only where a view lists a live change source.
            theme.editor.change_added = _rgb(0xAAC2AE);
            theme.editor.change_modified = _rgb(0x68A0A0);
            theme.editor.change_removed = _rgb(0xAD514C);
            theme.focus_ring = _rgb(0x68A0A0);
            theme.selection = theme.accent;            // the palette's text-selection is its interactive-normal, which is this theme's own input surface: invisible in a field
            theme.selection_inactive = _rgb(0x404448); // a grey between the surface and the accent
            theme.guide = _rgb(0xDBD3CA, 0.15f);       // its own text, translucent: chosen by eye on the canvas
            theme.shadow = _rgb(0x000000, 0.35f);
            // Tiniri's own warm palette: the teal accent for what a language reserves, the
            // cream text for what a person wrote, and the theme's red and orange for the rest
            theme.syntax.keyword = _rgb(0x68A0A0);
            theme.syntax.type = _rgb(0xAAC2AE);
            theme.syntax.function = _rgb(0xE0C08C);
            theme.syntax.variable = _rgb(0xDBD3CA);
            theme.syntax.field = _rgb(0xC9B8A8);
            theme.syntax.constant = _rgb(0xF5A571);
            theme.syntax.number = _rgb(0xF5A571);
            theme.syntax.string = _rgb(0xAAC2AE);
            theme.syntax.escape = _rgb(0xE0C08C);
            theme.syntax.comment = _rgb(0x6B645C);
            theme.syntax.operator_token = _rgb(0x938A80);
            theme.syntax.punctuation = _rgb(0x938A80);
            theme.syntax.preprocessor = _rgb(0xAD514C);
            theme.syntax.attribute = _rgb(0xE0C08C);
            theme.syntax.error = theme.error;
            _markup_by_role(&theme);
            _editor_marks(&theme);
            _grid_marks(&theme);
            _chart_marks(&theme, theme_preset_t::tiniri_dark);
            return theme;
        }

        static theme_t _tokens_tiniri_light()
        {
            theme_t theme = _tokens_dark();
            theme.light = true;
            theme.background = _rgb(0xFDFCFC);
            theme.background_recessed = _rgb(0xF7F3F0);
            theme.toolbar_background = _rgb(0xFDFCFC); // background's value: an in-content bar blends into the pane it sits on
            theme.table_stripe = _rgb(0xF5F3F2);       // a few percent off the page background: scannable, never loud
            theme.background_raised = _rgb(0xFFFFFF);
            theme.surface = _rgb(0xF7F3F0);         // interactive-normal
            theme.surface_hovered = _rgb(0xEDE9E1); // interactive-hover
            theme.surface_active = _rgb(0xE2DDD3);
            theme.border = _rgb(0xE0DAD2);
            theme.divider = _rgb(0xF7F3F0);       // background_recessed's value: the splitter melts into the chrome strips
            theme.chrome_border = _rgb(0xE0DAD2); // border's value: light chrome draws its content-facing edges
            theme.text = _rgb(0x333231);
            theme.text_muted = _rgb(0x807974);
            theme.text_disabled = _rgb(0xA9A29C);
            theme.button_surface = theme.surface; // a plain button reads like the input surface here
            theme.button_surface_hovered = theme.surface_hovered;
            theme.button_surface_active = theme.surface_active;
            theme.text_on_button_surface = theme.text;
            theme.text_on_accent = _rgb(0xFDFCFC);
            theme.text_on_danger = _rgb(0xFDFCFC);
            theme.accent = _rgb(0x538A8A); // interactive-accent
            // A light theme whose accent lightened under near-white words (0x5C9E9E: 3.00, a hair
            // under the floor), where Light's darkens. Halfway from rest to pressed.
            theme.accent_hovered = _rgb(0x4D8080);
            theme.accent_active = _rgb(0x477676);
            theme.danger = _rgb(0xAD514C);
            theme.danger_hovered = _rgb(0xCC645E);
            theme.danger_active = _rgb(0x8F423E);
            theme.success = _rgb(0x538A8A);
            theme.warning = _rgb(0xD28450);
            theme.error = _rgb(0xAD514C);
            theme.link = _rgb(0x356B94);
            // The change bar's green, blue and red (this theme's success, link and error): drawn only where a view lists a live change source.
            theme.editor.change_added = _rgb(0x538A8A);
            theme.editor.change_modified = _rgb(0x356B94);
            theme.editor.change_removed = _rgb(0xAD514C);
            theme.focus_ring = _rgb(0x538A8A);
            theme.selection = _rgb(0xDAE5E2);          // text-selection
            theme.selection_inactive = _rgb(0xE6E3DF); // the selection's lightness, its green taken out
            theme.guide = _rgb(0x6E56CF, 0.20f);       // a deep violet, translucent: chosen by eye on the canvas
            theme.shadow = _rgb(0x000000, 0.15f);
            // the light twin, darkened to read on cream
            theme.syntax.keyword = _rgb(0x356B94);
            theme.syntax.type = _rgb(0x538A8A);
            theme.syntax.function = _rgb(0x8A6A2F);
            theme.syntax.variable = _rgb(0x333231);
            theme.syntax.field = _rgb(0x5C534C);
            theme.syntax.constant = _rgb(0xC26A2C);
            theme.syntax.number = _rgb(0xC26A2C);
            theme.syntax.string = _rgb(0x3F7A5A);
            theme.syntax.escape = _rgb(0x8A6A2F);
            theme.syntax.comment = _rgb(0xA9A29C);
            theme.syntax.operator_token = _rgb(0x807974);
            theme.syntax.punctuation = _rgb(0x807974);
            theme.syntax.preprocessor = _rgb(0xAD514C);
            theme.syntax.attribute = _rgb(0x8A6A2F);
            theme.syntax.error = theme.error;
            _markup_by_role(&theme);
            _editor_marks(&theme);
            _grid_marks(&theme);
            _chart_marks(&theme, theme_preset_t::tiniri_light);
            return theme;
        }

        // "Default" - preset 0, what a zero-initialised description_t gets. Its palette is pyco
        // base's own, picked for it: its chrome is lighter than its panels, the reverse of the VS
        // Code themes above. Its text greys and its success, warning and error colors are One
        // Dark's values, and its two selections VS Code's. Its metrics: 32 pt controls, 4 pt
        // rounding, flat.
        static theme_t _tokens_default()
        {
            theme_t theme = _tokens_dark();
            theme.light = false;
            theme.background = _rgb(0x2C2C2C);
            theme.background_recessed = _rgb(0x363636); // the chrome: window, title bar and headers - lighter than the panels
            theme.toolbar_background = _rgb(0x2C2C2C);  // background's value: an in-content bar blends into the pane it sits on
            theme.table_stripe = _rgb(0x1E1E1E);        // a few percent off the SURFACE a table's rows sit on, away from the
                                                        // interactive states: 0x313131 was a few percent off the page
                                                        // background, and this is the one preset whose surface (0x242424) is
                                                        // darker than its background - so the stripe came out above
                                                        // surface_hovered, and a striped row read as more hovered than a
                                                        // hovered one, with a selection landing on the stripe's own value
            theme.background_raised = _rgb(0x2C2C2C);   // the panels' color: a raised layer's 1 px border separates it
            theme.surface = _rgb(0x242424);             // fields and wells
            theme.surface_hovered = _rgb(0x2E2E2E);     // a white 6 % wash over the field
            theme.surface_active = _rgb(0x363636);      // a white 10 % wash
            theme.button_surface = _rgb(0x363636);      // a plain button sits at the header level
            theme.button_surface_hovered = _rgb(0x404040);
            theme.button_surface_active = _rgb(0x4A4A4A);
            theme.text_on_button_surface = _rgb(0xABB2BF);
            theme.border = _rgb(0x464A52);
            theme.divider = _rgb(0x363636); // background_recessed's value (and border's): the splitter melts into the chrome strips
            theme.text = _rgb(0xABB2BF);
            theme.text_muted = _rgb(0x828997);
            theme.text_disabled = _rgb(0x5C6370);
            theme.text_on_accent = _rgb(0xE8E8E8);
            theme.text_on_danger = _rgb(0xF4F4F0); // white on the strong red
            theme.accent = _rgb(0x5F5F5F);
            theme.accent_hovered = _rgb(0x6E6E6E); // stepped from the accent: the link blue below would be a jarring hover for a grey fill
            theme.accent_active = _rgb(0x545454);
            theme.danger = _rgb(0xC34128); // a full red, not a pastel
            theme.danger_hovered = _rgb(0xD75235);
            theme.danger_active = _rgb(0xA43620);
            theme.success = _rgb(0x98C379);
            theme.warning = _rgb(0xE5C07B);
            theme.error = _rgb(0xE06C75);
            theme.link = _rgb(0x78BEF7); // the palette's highlight blue
            // The change bar's green, blue and red (this theme's success, link and error): drawn only where a view lists a live change source.
            theme.editor.change_added = _rgb(0x98C379);
            theme.editor.change_modified = _rgb(0x78BEF7);
            theme.editor.change_removed = _rgb(0xE06C75);
            theme.focus_ring = _rgb(0x78BEF7);                                             // the same blue, where a focus ring wants to be seen
            theme.selection_inactive = _rgb(0x3A3D41);                                     // the same palette's inactive selection
            theme.guide = _rgb(0xABB2BF, 0.15f);                                           // its own text, translucent: chosen by eye on the canvas
            theme.selection = _rgb(0x264F78);                                              // the text-selection fill
            theme.shadow = {0x14 / 255.0f, 0x14 / 255.0f, 0x14 / 255.0f, 180.0f / 255.0f}; // the dim behind a modal
            theme.control_height = 32.0f;
            theme.corner_radius = 4.0f;
            theme.corner_radius_large = 6.0f;
            theme.border_width = 0.0f;     // flat controls
            theme.focus_ring_width = 2.0f; // the keyboard's ring, in `focus_ring`. Drawn for keyboard focus only, so it costs a mouse user nothing
            theme.padding_x = 8.0f;
            theme.spacing_x = 8.0f;
            theme.spacing_y = 4.0f;
            // Monochrome by design, so code is told apart by weight of grey plus the four
            // semantic colors the preset already carries - a theme with no syntax colors at
            // all is what this group exists to prevent, and a grey scale is still a scale.
            theme.syntax.keyword = _rgb(0xE8E8E8);
            theme.syntax.type = _rgb(0xC8C8C8);
            theme.syntax.function = _rgb(0xDCDCDC);
            theme.syntax.variable = _rgb(0xB4B4B4);
            theme.syntax.field = _rgb(0xB4B4B4);
            theme.syntax.constant = theme.warning;
            theme.syntax.number = theme.warning;
            theme.syntax.string = theme.success;
            theme.syntax.escape = _rgb(0xE8E8E8);
            theme.syntax.comment = _rgb(0x7A7A7A);
            theme.syntax.operator_token = _rgb(0x9A9A9A);
            theme.syntax.punctuation = _rgb(0x9A9A9A);
            theme.syntax.preprocessor = theme.link;
            theme.syntax.attribute = _rgb(0xDCDCDC);
            theme.syntax.error = theme.error;
            _markup_by_role(&theme);
            _editor_marks(&theme);
            _grid_marks(&theme);
            _chart_marks(&theme, theme_preset_t::default_theme);
            return theme;
        }

        theme_t theme_tokens(theme_preset_t preset)
        {
            switch (preset)
            {
            case theme_preset_t::light:
                return _tokens_light();
            case theme_preset_t::one_dark:
                return _tokens_one_dark();
            case theme_preset_t::tiniri_dark:
                return _tokens_tiniri_dark();
            case theme_preset_t::tiniri_light:
                return _tokens_tiniri_light();
            case theme_preset_t::dark:
                return _tokens_dark();
            case theme_preset_t::default_theme:
            default:
                return _tokens_default();
            }
        }

        // ---- theme files --------------------------------------------------------------------
        // One `theme` record, one attribute per token. The same table drives save, load and the
        // schema that validates a file before any token is taken from it.
#define PYCO_THEME_FIELD_COLOR(name) theme_color_field(nullptr, #name, (uint32_t)offsetof(theme_t, name))
#define PYCO_THEME_FIELD_FLOAT(name) theme_number_field(nullptr, #name, (uint32_t)offsetof(theme_t, name))
#define PYCO_THEME_FIELD_FLAG(name) theme_flag_field(nullptr, #name, (uint32_t)offsetof(theme_t, name))
#define PYCO_THEME_FIELD_SYNTAX(name) theme_color_field("syntax", #name, (uint32_t)offsetof(theme_t, syntax.name))
#define PYCO_THEME_FIELD_EDITOR(name) theme_color_field("editor", #name, (uint32_t)offsetof(theme_t, editor.name))
#define PYCO_THEME_FIELD_CHART(name) theme_color_field("chart", #name, (uint32_t)offsetof(theme_t, chart.name))
#define PYCO_THEME_FIELD_GRID(name) theme_color_field("grid", #name, (uint32_t)offsetof(theme_t, grid.name))
// The palette is twelve explicit keys rather than an index into something: the field table has no
// array form, and an author overriding the third series color should write `series_3`.
#define PYCO_THEME_FIELD_CHART_SERIES(number) theme_color_field("chart", "series_" #number, (uint32_t)(offsetof(theme_t, chart.series) + ((number) - 1) * sizeof(color_t)))
        static const theme_field_t THEME_FIELDS[] = {
            // Metrics first: control_height is the one value to change to resize every control,
            // so a theme file opens with it.
            PYCO_THEME_FIELD_FLOAT(control_height),
            PYCO_THEME_FIELD_FLOAT(control_height_small),
            PYCO_THEME_FIELD_FLOAT(toolbar_compact_height),
            PYCO_THEME_FIELD_FLOAT(corner_radius),
            PYCO_THEME_FIELD_FLOAT(corner_radius_large),
            PYCO_THEME_FIELD_FLOAT(border_width),
            PYCO_THEME_FIELD_FLOAT(divider_width),
            PYCO_THEME_FIELD_FLOAT(focus_ring_width),
            PYCO_THEME_FIELD_FLOAT(tooltip_arrow),
            PYCO_THEME_FIELD_FLAG(large_menus), // false: every menu at the small control size
            PYCO_THEME_FIELD_FLOAT(padding_x),
            PYCO_THEME_FIELD_FLOAT(tab_padding_x),
            PYCO_THEME_FIELD_FLOAT(spacing_x),
            PYCO_THEME_FIELD_FLOAT(spacing_y),
            PYCO_THEME_FIELD_FLOAT(font_size),
            PYCO_THEME_FIELD_FLOAT(heading_size),
            // Motion: the three durations round-trip like any other number. The curve and the
            // spring do not - an easing_t carries a function pointer, which is not a thing a text
            // file can name, and a preset that wants a curve of its own says so in code. A theme
            // file naming half of one would be a value that silently did not survive a save.
            PYCO_THEME_FIELD_FLOAT(motion_fast),
            PYCO_THEME_FIELD_FLOAT(motion_normal),
            PYCO_THEME_FIELD_FLOAT(motion_slow),
            // What the colors below are: a light theme or a dark one.
            PYCO_THEME_FIELD_FLAG(light),
            PYCO_THEME_FIELD_COLOR(background),
            PYCO_THEME_FIELD_COLOR(background_recessed),
            PYCO_THEME_FIELD_COLOR(toolbar_background),
            PYCO_THEME_FIELD_COLOR(table_stripe),
            PYCO_THEME_FIELD_COLOR(background_raised),
            PYCO_THEME_FIELD_COLOR(surface),
            PYCO_THEME_FIELD_COLOR(surface_hovered),
            PYCO_THEME_FIELD_COLOR(surface_active),
            PYCO_THEME_FIELD_COLOR(border),
            PYCO_THEME_FIELD_COLOR(divider),
            PYCO_THEME_FIELD_COLOR(chrome_border),
            PYCO_THEME_FIELD_COLOR(text),
            PYCO_THEME_FIELD_COLOR(text_muted),
            PYCO_THEME_FIELD_COLOR(text_disabled),
            PYCO_THEME_FIELD_COLOR(button_surface),
            PYCO_THEME_FIELD_COLOR(button_surface_hovered),
            PYCO_THEME_FIELD_COLOR(button_surface_active),
            PYCO_THEME_FIELD_COLOR(text_on_button_surface),
            PYCO_THEME_FIELD_COLOR(text_on_accent),
            PYCO_THEME_FIELD_COLOR(text_on_danger),
            PYCO_THEME_FIELD_COLOR(accent),
            PYCO_THEME_FIELD_COLOR(accent_hovered),
            PYCO_THEME_FIELD_COLOR(accent_active),
            PYCO_THEME_FIELD_COLOR(danger),
            PYCO_THEME_FIELD_COLOR(danger_hovered),
            PYCO_THEME_FIELD_COLOR(danger_active),
            PYCO_THEME_FIELD_COLOR(success),
            PYCO_THEME_FIELD_COLOR(warning),
            PYCO_THEME_FIELD_COLOR(error),
            PYCO_THEME_FIELD_COLOR(link),
            PYCO_THEME_FIELD_COLOR(focus_ring),
            PYCO_THEME_FIELD_COLOR(selection),
            PYCO_THEME_FIELD_COLOR(selection_inactive),
            PYCO_THEME_FIELD_COLOR(guide),
            PYCO_THEME_FIELD_COLOR(shadow),
            // `theme syntax` and `theme editor`: the same table, sectioned by the group the
            // record's name selects. The one key that cannot be spelled as its member
            // is `operator`, which is a C++ keyword.
            PYCO_THEME_FIELD_SYNTAX(keyword),
            PYCO_THEME_FIELD_SYNTAX(type),
            PYCO_THEME_FIELD_SYNTAX(function),
            PYCO_THEME_FIELD_SYNTAX(variable),
            PYCO_THEME_FIELD_SYNTAX(field),
            PYCO_THEME_FIELD_SYNTAX(constant),
            PYCO_THEME_FIELD_SYNTAX(number),
            PYCO_THEME_FIELD_SYNTAX(string),
            PYCO_THEME_FIELD_SYNTAX(escape),
            PYCO_THEME_FIELD_SYNTAX(comment),
            theme_color_field("syntax", "operator", (uint32_t)offsetof(theme_t, syntax.operator_token)),
            PYCO_THEME_FIELD_SYNTAX(punctuation),
            PYCO_THEME_FIELD_SYNTAX(preprocessor),
            PYCO_THEME_FIELD_SYNTAX(attribute),
            PYCO_THEME_FIELD_SYNTAX(error),
            PYCO_THEME_FIELD_SYNTAX(heading), // markup's: absent from a file, the base's value stands
            PYCO_THEME_FIELD_SYNTAX(emphasis),
            PYCO_THEME_FIELD_SYNTAX(strong),
            PYCO_THEME_FIELD_SYNTAX(link),
            PYCO_THEME_FIELD_SYNTAX(link_target),
            PYCO_THEME_FIELD_SYNTAX(code),
            PYCO_THEME_FIELD_SYNTAX(quote),
            PYCO_THEME_FIELD_EDITOR(background),
            PYCO_THEME_FIELD_EDITOR(gutter),
            PYCO_THEME_FIELD_EDITOR(line_number),
            PYCO_THEME_FIELD_EDITOR(line_number_active),
            PYCO_THEME_FIELD_EDITOR(current_line),
            PYCO_THEME_FIELD_EDITOR(indent_guide),
            PYCO_THEME_FIELD_EDITOR(whitespace),
            PYCO_THEME_FIELD_EDITOR(bracket_match),
            PYCO_THEME_FIELD_EDITOR(find_match),
            PYCO_THEME_FIELD_EDITOR(find_current),
            PYCO_THEME_FIELD_EDITOR(word_highlight),
            PYCO_THEME_FIELD_EDITOR(hint),
            PYCO_THEME_FIELD_EDITOR(change_added),
            PYCO_THEME_FIELD_EDITOR(change_modified),
            PYCO_THEME_FIELD_EDITOR(change_removed),
            PYCO_THEME_FIELD_CHART(plot_background),
            PYCO_THEME_FIELD_CHART(grid),
            PYCO_THEME_FIELD_CHART(grid_minor),
            PYCO_THEME_FIELD_CHART(axis),
            PYCO_THEME_FIELD_CHART(axis_label),
            PYCO_THEME_FIELD_CHART(axis_title),
            PYCO_THEME_FIELD_CHART(crosshair),
            PYCO_THEME_FIELD_CHART(brush),
            PYCO_THEME_FIELD_CHART_SERIES(1),
            PYCO_THEME_FIELD_CHART_SERIES(2),
            PYCO_THEME_FIELD_CHART_SERIES(3),
            PYCO_THEME_FIELD_CHART_SERIES(4),
            PYCO_THEME_FIELD_CHART_SERIES(5),
            PYCO_THEME_FIELD_CHART_SERIES(6),
            PYCO_THEME_FIELD_CHART_SERIES(7),
            PYCO_THEME_FIELD_CHART_SERIES(8),
            PYCO_THEME_FIELD_CHART_SERIES(9),
            PYCO_THEME_FIELD_CHART_SERIES(10),
            PYCO_THEME_FIELD_CHART_SERIES(11),
            PYCO_THEME_FIELD_CHART_SERIES(12),
            PYCO_THEME_FIELD_CHART(sequential_low),
            PYCO_THEME_FIELD_CHART(sequential_high),
            PYCO_THEME_FIELD_CHART(diverging_low),
            PYCO_THEME_FIELD_CHART(diverging_middle),
            PYCO_THEME_FIELD_CHART(diverging_high),
            // `theme grid`: the data grid's own surfaces and marks. Colors only - the
            // sizes come from `control_height`, which is the one knob a theme file opens with, and
            // a second set of height tokens here would be a second answer to a question the theme
            // has already answered.
            PYCO_THEME_FIELD_GRID(surface),
            PYCO_THEME_FIELD_GRID(stripe),
            PYCO_THEME_FIELD_GRID(gridline),
            PYCO_THEME_FIELD_GRID(header),
            PYCO_THEME_FIELD_GRID(header_text),
            PYCO_THEME_FIELD_GRID(header_active),
            PYCO_THEME_FIELD_GRID(band_seam),
            PYCO_THEME_FIELD_GRID(selection),
            PYCO_THEME_FIELD_GRID(active_outline),
            PYCO_THEME_FIELD_GRID(fill_handle),
            PYCO_THEME_FIELD_GRID(pending),
        };
#undef PYCO_THEME_FIELD_COLOR
#undef PYCO_THEME_FIELD_FLOAT
#undef PYCO_THEME_FIELD_FLAG
#undef PYCO_THEME_FIELD_SYNTAX
#undef PYCO_THEME_FIELD_CHART
#undef PYCO_THEME_FIELD_CHART_SERIES
#undef PYCO_THEME_FIELD_EDITOR

        // Each kind of field's three facts - written, read, and checked by the schema - one switch each
        // with no default, so a kind added is named by -Wswitch everywhere it must be said.
        // False, said by the writer, when its room was refused: the theme's save then writes nothing.
        static bool _write_field(document::record_t *record, const theme_field_t &field, const void *base)
        {
            const void *value = (const uint8_t *)base + field.offset;
            switch (field.kind)
            {
            case theme_field_kind_t::color:
                return document::write_color(record, string(field.key), *(const color_t *)value);
            case theme_field_kind_t::number:
                return document::write_float32(record, string(field.key), *(const float32_t *)value);
            case theme_field_kind_t::flag:
                return document::write_bool(record, string(field.key), *(const bool *)value);
            }
            return false;
        }

        static void _read_field(const document::record_t &record, const theme_field_t &field, void *base)
        {
            void *value = (uint8_t *)base + field.offset;
            switch (field.kind) // absent: the caller's value stands
            {
            case theme_field_kind_t::color:
                document::read_color(record, string(field.key), (color_t *)value);
                return;
            case theme_field_kind_t::number:
            {
                // **A number in a theme is finite**: the format reads `nan` and `inf` as numbers, and every
                // token a theme sets is a measure - a size, a radius, a time. One that is not is refused at this door, said
                // with its key, and the value before it stands.
                float32_t number = 0.0f;
                if (document::read_float32(record, string(field.key), &number))
                {
                    if (isfinite(number))
                    {
                        *(float32_t *)value = number;
                    }
                    else
                    {
                        set_error("ui: theme: '%s' is %g: a theme's number is finite; the value before it stands", field.key, (double)number);
                    }
                }
                return;
            }
            case theme_field_kind_t::flag:
                document::read_bool(record, string(field.key), (bool *)value);
                return;
            }
        }

        static document::field_kind_t _schema_kind(theme_field_kind_t kind)
        {
            switch (kind)
            {
            case theme_field_kind_t::color:
                return document::field_kind_t::color;
            case theme_field_kind_t::number:
                return document::field_kind_t::float32;
            case theme_field_kind_t::flag:
                return document::field_kind_t::boolean;
            }
            return document::field_kind_t::float32; // a value outside the enum, which set_theme_fields refuses
        }

        static size_t _field_size(theme_field_kind_t kind)
        {
            switch (kind)
            {
            case theme_field_kind_t::color:
                return sizeof(color_t);
            case theme_field_kind_t::number:
                return sizeof(float32_t);
            case theme_field_kind_t::flag:
                return sizeof(bool);
            }
            return 0; // a value outside the enum: no field, refused by set_theme_fields
        }

        static bool _field_in_group(const theme_field_t &field, string_t group)
        {
            string_t own = string(field.group ? field.group : "");
            return string_equals(own, group);
        }

        // ---- the colors a style file names ------------------------------------------------------
        // `token <name>` in a style file names a color of the base `theme`
        // record by the key a theme file writes it under: one table for the two files, so a name
        // that loads in one is a name in the other.

        uint32_t _theme_color_key(string_t name)
        {
            for (uint32_t field_index = 0; field_index < PYCO_COUNT_OF(THEME_FIELDS); field_index++)
            {
                const theme_field_t &field = THEME_FIELDS[field_index];
                if (field.kind == theme_field_kind_t::color && _field_in_group(field, string("")) && string_equals(name, string(field.key)))
                {
                    return field_index + 1;
                }
            }
            return 0;
        }

        const char *_theme_color_key_name(uint32_t key) { return key && key <= PYCO_COUNT_OF(THEME_FIELDS) ? THEME_FIELDS[key - 1].key : nullptr; }

        color_t _theme_color(const theme_t &theme, uint32_t key)
        {
            color_t color = {};
            if (key && key <= PYCO_COUNT_OF(THEME_FIELDS))
            {
                memcpy(&color, (const uint8_t *)&theme + THEME_FIELDS[key - 1].offset, sizeof(color));
            }
            return color;
        }

        // Every distinct group in one table, appended to what the caller already has, in order of
        // first appearance; the base record (an empty group) is not one of them. pyco base's own
        // tokens have groups too (`syntax`, `editor`), so this walks a table
        // rather than the extension.
        static uint32_t _table_groups(const theme_field_t *fields, uint32_t count, string_t *groups, uint32_t written, uint32_t capacity)
        {
            for (uint32_t field_index = 0; field_index < count; field_index++)
            {
                string_t group = string(fields[field_index].group ? fields[field_index].group : "");
                if (group.length == 0)
                {
                    continue;
                }
                bool seen = false;
                for (uint32_t group_index = 0; group_index < written && !seen; group_index++)
                {
                    seen = string_equals(groups[group_index], group);
                }
                if (!seen && written < capacity)
                {
                    groups[written++] = group;
                }
            }
            return written;
        }

        static bool _known_group(const string_t *groups, uint32_t count, string_t name)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                if (string_equals(groups[index], name))
                {
                    return true;
                }
            }
            return false;
        }

        // The schema cannot catch this one: every `theme <group>` record has the type `theme` and
        // the schema's one type carries every key of every group, so a misspelt group validates
        // and is then quietly read by nobody. The message is the schema's shape, down to the
        // nearest name, because that is what the reader of a theme file already knows how to read.
        static void _unknown_group_error(const char *path, const document::record_t &record, const string_t *groups, uint32_t count)
        {
            const string_t *nearest = nullptr;
            uint32_t best = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t distance = document::_edit_distance(groups[index], record.name);
                if (distance && (!nearest || distance < best))
                {
                    nearest = &groups[index];
                    best = distance;
                }
            }
            if (nearest && best * 3 <= record.name.length + 3) // near enough to be a typo rather than another word
            {
                set_error("%s:%u: theme: unknown group '%.*s' (did you mean '%.*s'?)", path, record.line, (int)record.name.length, record.name.data, (int)nearest->length, nearest->data);
                return;
            }
            set_error("%s:%u: theme: unknown group '%.*s'", path, record.line, (int)record.name.length, record.name.data);
        }

        // An app's extra tokens (set_theme_fields) reach the round trip as this: the registration
        // reduced to what reading and writing need. A null extension covers pyco base's own tokens
        // alone, which is the file-taking overload.
        struct _theme_extension_t
        {
            void *storage;               // the app's own token struct, never owned
            size_t size;                 // its size: a load reads into a copy of it
            const theme_field_t *fields; // its table; outlives the context
            uint32_t count;
        };

        // Writes the base `theme` record - pyco base's tokens plus any ungrouped app fields - and
        // one `theme <group>` record per group the app declared, then - given a context - one
        // `gradient` record per named gradient a theme file declared. `extension` and `state` may
        // be null: then only pyco base's own tokens are written.
        static bool _theme_write(const theme_t &theme, const _theme_extension_t *extension, const char *path, _context_t *state)
        {
            document::document_t file = {}; // init() destroys a live document first: never hand it stack garbage
            document::init(allocator_temporary(), &file);
            document::record_t *base = document::add(&file, string("theme"), {});
            if (!base)
            {
                document::destroy(&file); // said by add: the file is as it was
                return false;
            }
            for (uint32_t field_index = 0; field_index < PYCO_COUNT_OF(THEME_FIELDS); field_index++)
            {
                if (_field_in_group(THEME_FIELDS[field_index], string("")))
                {
                    if (!_write_field(base, THEME_FIELDS[field_index], &theme))
                    {
                        document::destroy(&file); // said by the writer: the file is as it was
                        return false;
                    }
                }
            }
            if (extension && extension->storage)
            {
                for (uint32_t field_index = 0; field_index < extension->count; field_index++)
                {
                    const theme_field_t &field = extension->fields[field_index];
                    if (_field_in_group(field, string("")))
                    {
                        if (!_write_field(base, field, extension->storage))
                        {
                            document::destroy(&file); // said by the writer: the file is as it was
                            return false;
                        }
                    }
                }
            }
            // One record per group, pyco base's own first and the app's after them - and a group
            // both declare is one record, because a group is a section of the file rather than a
            // table's private space.
            string_t groups[MAXIMUM_THEME_GROUPS * 2];
            uint32_t group_count = _table_groups(THEME_FIELDS, (uint32_t)PYCO_COUNT_OF(THEME_FIELDS), groups, 0, PYCO_COUNT_OF(groups));
            if (extension && extension->storage)
            {
                group_count = _table_groups(extension->fields, extension->count, groups, group_count, PYCO_COUNT_OF(groups));
            }
            for (uint32_t group_index = 0; group_index < group_count; group_index++)
            {
                document::record_t *record = document::add_blank(base) ? document::add(&file, string("theme"), groups[group_index]) : nullptr;
                if (!record)
                {
                    document::destroy(&file); // said by the door that refused: the file is as it was
                    return false;
                }
                for (uint32_t field_index = 0; field_index < PYCO_COUNT_OF(THEME_FIELDS); field_index++)
                {
                    if (_field_in_group(THEME_FIELDS[field_index], groups[group_index]))
                    {
                        if (!_write_field(record, THEME_FIELDS[field_index], &theme))
                        {
                            document::destroy(&file); // said by the writer: the file is as it was
                            return false;
                        }
                    }
                }
                if (extension && extension->storage)
                {
                    for (uint32_t field_index = 0; field_index < extension->count; field_index++)
                    {
                        const theme_field_t &field = extension->fields[field_index];
                        if (_field_in_group(field, groups[group_index]))
                        {
                            if (!_write_field(record, field, extension->storage))
                            {
                                document::destroy(&file); // said by the writer: the file is as it was
                                return false;
                            }
                        }
                    }
                }
                base = record; // the blank goes after the record just written
            }
            for (uint32_t slot = 0; state && state->share->gradients && slot < MAXIMUM_GRADIENTS; slot++)
            {
                const _gradient_slot_t &entry = state->share->gradients[slot];
                if (!entry.name || entry.origin != _gradient_origin_t::theme)
                {
                    continue;
                }
                document::record_t *record = document::add_blank(base) ? document::add(&file, string("gradient"), string(entry.name)) : nullptr;
                if (!record)
                {
                    document::destroy(&file); // said by the door that refused: the file is as it was
                    return false;
                }
                gradient_write(record, entry.value);
                base = record;
            }
            bool saved = document::save(file, path);
            document::destroy(&file);
            return saved;
        }

        // Reads into `theme` and, when `state` has fields registered, into its storage - and,
        // given a context, registers the file's `gradient` records into its pool. Keys present
        // override, missing ones keep what the caller had. **All or nothing**: pyco base's tokens are
        // read into a copy of `theme` and the app's into a copy of its storage, the gradients are
        // read whole and registered as one batch the pool has already been measured for, and the
        // two copies are put back only after that - so a refused file leaves the tokens, the app's
        // fields and the pool exactly as they were.
        static bool _theme_read(const char *path, theme_t *theme, const _theme_extension_t *extension, _context_t *state)
        {
            allocator_t *temporary = allocator_temporary();
            document::document_t file = {}; // load() inits over what is there: never hand it stack garbage
            if (!document::load(temporary, path, &file))
            {
                return false; // error() names the line
            }
            document::schema_t schema = {};
            document::schema_init(temporary, &schema);
            // One `theme` type covering every key of every group: the record name selects which
            // fields are read, the schema is what catches a typo and a value of the wrong kind.
            document::schema_type_t *type = document::schema_add_type(&schema, {.name = "theme"});
            for (uint32_t field_index = 0; field_index < PYCO_COUNT_OF(THEME_FIELDS); field_index++)
            {
                const theme_field_t &field = THEME_FIELDS[field_index];
                // **A key appears in more than one group, and one type covers them all.**
                // `background`, `surface`, `selection` and `error` are top-level tokens *and*
                // fields of `theme.editor`, `theme.chart` and `theme.syntax` - so adding every
                // field blindly asks `schema_add_field` for a name it already has, which fails
                // and, because a schema problem is a real failure, calls `set_error`. Every
                // theme file in every app therefore logged four errors on load and the
                // design_system's hot-reload loop logged them on every save. The same guard the
                // extension loop below has already had.
                if (!document::schema_find_field(*type, string(field.key)))
                {
                    document::schema_add_field(type, {.key = field.key, .kind = _schema_kind(field.kind), .optional = true});
                }
            }
            bool app_fields = extension && extension->storage && extension->size > 0;
            if (app_fields)
            {
                for (uint32_t field_index = 0; field_index < extension->count; field_index++)
                {
                    const theme_field_t &field = extension->fields[field_index];
                    if (!document::schema_find_field(*type, string(field.key)))
                    {
                        document::schema_add_field(type, {.key = field.key, .kind = _schema_kind(field.kind), .optional = true});
                    }
                }
            }
            // A theme file's **other half**: `style` records, which `styles_load` reads and this
            // loader ignores. Declared as an open type rather than left out, because validation
            // refuses a record type the schema has never heard of - so one file carrying both
            // halves, which is the whole point of putting them in one file, would fail here.
            document::schema_add_type(&schema, {.name = "style", .name_rule = document::name_rule_t::required, .allow_unknown = true});
            // ...and `gradient` records, which a context's load registers (gradient_read checks
            // them itself) and a load into a bare theme_t, with no context to hold them, passes over.
            document::schema_add_type(&schema, {.name = "gradient", .name_rule = document::name_rule_t::required, .allow_unknown = true});
            list_t<document::problem_t> problems;
            list_init(&problems, temporary);
            bool loaded = document::validate(file, schema, &problems);
            if (!loaded)
            {
                char text[LOG_BUFFER_SIZE];
                document::problem_format(problems.data[0], text, sizeof(text)); // the first of them, its place in front; validate listed every one
                set_error("%s", text);
            }
            else if (!document::find_next(&file, string("theme"), nullptr))
            {
                set_error("%s: no `theme` record", path);
                loaded = false;
            }
            else
            {
                // Every group anyone declares: pyco base's own and the app's. A record naming one
                // that is in neither is a mistake and is said so - a theme file whose `syntax`
                // section is spelt wrong would otherwise load cleanly and change nothing, which
                // is the failure worth preventing here. An app registers its fields before it
                // loads a theme, or its own groups are the ones reported unknown.
                string_t groups[MAXIMUM_THEME_GROUPS * 2];
                uint32_t group_count = _table_groups(THEME_FIELDS, (uint32_t)PYCO_COUNT_OF(THEME_FIELDS), groups, 0, PYCO_COUNT_OF(groups));
                if (app_fields)
                {
                    group_count = _table_groups(extension->fields, extension->count, groups, group_count, PYCO_COUNT_OF(groups));
                }
                theme_t result = *theme;
                // The app's fields are read into a copy of its storage for the reason pyco base's are
                // read into a copy of the theme: a record further down the file may still refuse it.
                void *storage = nullptr;
                if (app_fields)
                {
                    storage = allocate(temporary, extension->size);
                    if (!storage)
                    {
                        set_error("%s: out of memory", path);
                        loaded = false;
                    }
                    else
                    {
                        memcpy(storage, extension->storage, extension->size);
                    }
                }
                for (document::record_t *record = document::find_next(&file, string("theme"), nullptr); record && loaded; record = document::find_next(&file, string("theme"), record))
                {
                    if (record->name.length && !_known_group(groups, group_count, record->name))
                    {
                        loaded = false;
                        _unknown_group_error(path, *record, groups, group_count);
                        break;
                    }
                    for (uint32_t field_index = 0; field_index < PYCO_COUNT_OF(THEME_FIELDS); field_index++)
                    {
                        if (_field_in_group(THEME_FIELDS[field_index], record->name))
                        {
                            _read_field(*record, THEME_FIELDS[field_index], &result);
                        }
                    }
                    for (uint32_t field_index = 0; storage && field_index < extension->count; field_index++)
                    {
                        const theme_field_t &field = extension->fields[field_index];
                        if (_field_in_group(field, record->name))
                        {
                            _read_field(*record, field, storage);
                        }
                    }
                }
                // The gradients read whole before any of them is registered. A name two records
                // give is refused at the second one's line - which of the two the file meant is not
                // a question a loader should answer, the rule a style's second base record and a
                // sheet's second sprite follow.
                struct _named_run_t
                {
                    char name[128];
                    uint32_t line;
                    gradient_t value;
                };
                list_t<_named_run_t> runs;
                list_init(&runs, temporary);
                for (document::record_t *record = document::find_next(&file, string("gradient"), nullptr); state && record && loaded; record = document::find_next(&file, string("gradient"), record))
                {
                    _named_run_t *run = list_push_zeroed(&runs);
                    if (record->name.length + 1 > sizeof(run->name))
                    {
                        set_error("%s:%u: a gradient's name is longer than %u bytes", path, record->line, (uint32_t)sizeof(run->name) - 1);
                        loaded = false;
                        break;
                    }
                    memcpy(run->name, record->name.data, record->name.length);
                    run->line = record->line;
                    for (uint32_t earlier = 0; earlier + 1 < runs.length && loaded; earlier++)
                    {
                        if (strcmp(runs.data[earlier].name, run->name) == 0)
                        {
                            set_error("%s:%u: gradient \"%s\": a second `gradient` record for one name (the first is at line %u)", path, record->line, run->name, runs.data[earlier].line);
                            loaded = false;
                        }
                    }
                    loaded = loaded && gradient_read(*record, &run->value);
                }
                if (loaded && runs.length)
                {
                    // One batch, measured against the pool before a slot is written: the one step
                    // left that can refuse, so it goes before the two copies are put back.
                    _named_gradient_t *batch = allocate_array<_named_gradient_t>(temporary, runs.length);
                    if (!batch)
                    {
                        set_error("%s: out of memory", path);
                        loaded = false;
                    }
                    for (uint32_t index = 0; batch && index < runs.length; index++)
                    {
                        batch[index] = {runs.data[index].name, &runs.data[index].value};
                    }
                    loaded = loaded && _register_gradients(state, batch, runs.length, _gradient_origin_t::theme, path);
                }
                if (loaded)
                {
                    *theme = result; // nothing is written to any of them until the whole file reads
                    if (storage)
                    {
                        memcpy(extension->storage, storage, extension->size);
                    }
                }
                list_free(&runs);
            }
            list_free(&problems);
            document::schema_destroy(&schema);
            document::destroy(&file);
            return loaded;
        }

        bool theme_save(const theme_t &theme, const char *path) { return _theme_write(theme, nullptr, path, nullptr); }
        bool theme_load(const char *path, theme_t *theme) { return _theme_read(path, theme, nullptr, nullptr); }

        // ---- an app's own tokens ------------------------------------------------------------

        // set_theme_fields' checks over the caller's table alone: an identifier for every key
        // and group, no duplicate key within a group, nothing reading past the storage, and no
        // more groups than a file may carry. What is done with a valid table is the context's.
        static bool _theme_fields_valid(const char *call, void *storage, size_t size, const theme_field_t *fields, uint32_t count)
        {
            if (count > 0 && (!storage || !fields))
            {
                set_error("%s: %u fields but no storage or table", call, count);
                return false;
            }
            uint32_t groups_seen = 0;
            string_t groups[MAXIMUM_THEME_GROUPS];
            for (uint32_t field_index = 0; field_index < count; field_index++)
            {
                const theme_field_t &field = fields[field_index];
                string_t group = string(field.group ? field.group : "");
                if (!field.key || !document::_is_identifier(string(field.key)))
                {
                    set_error("%s: field %u: key '%s' is not an identifier", call, field_index, field.key ? field.key : "");
                    return false;
                }
                if (group.length > 0 && !document::_is_identifier(group))
                {
                    set_error("%s: field %u: group '%s' is not an identifier", call, field_index, field.group);
                    return false;
                }
                size_t field_size = _field_size(field.kind);
                if (field_size == 0)
                {
                    set_error("%s: field '%s': kind %u is no theme_field_kind_t", call, field.key, (uint32_t)field.kind);
                    return false;
                }
                if ((size_t)field.offset + field_size > size)
                {
                    set_error("%s: field '%s' reads past the %zu byte storage", call, field.key, size);
                    return false;
                }
                for (uint32_t other = 0; other < field_index; other++)
                {
                    if (string_equals(string(fields[other].key), string(field.key)) && _field_in_group(fields[other], group))
                    {
                        set_error("%s: '%s' appears twice in group '%s'", call, field.key, group.length ? field.group : "(base)");
                        return false;
                    }
                }
                // A group is a section of the file that both tables write into, so a key that is
                // already one of pyco base's in that group would be read into both and written
                // twice. An app names its own; it does not shadow.
                for (uint32_t own = 0; own < PYCO_COUNT_OF(THEME_FIELDS); own++)
                {
                    if (string_equals(string(THEME_FIELDS[own].key), string(field.key)) && _field_in_group(THEME_FIELDS[own], group))
                    {
                        set_error("%s: '%s' is one of pyco base's own tokens in group '%s'", call, field.key, group.length ? field.group : "(base)");
                        return false;
                    }
                }
                if (group.length > 0)
                {
                    bool seen = false;
                    for (uint32_t group_index = 0; group_index < groups_seen && !seen; group_index++)
                    {
                        seen = string_equals(groups[group_index], group);
                    }
                    if (!seen)
                    {
                        if (groups_seen >= PYCO_COUNT_OF(groups))
                        {
                            set_error("%s: more than %u groups", call, (uint32_t)PYCO_COUNT_OF(groups));
                            return false;
                        }
                        groups[groups_seen++] = group;
                    }
                }
            }
            return true;
        }

        // The core's three context-taking theme calls. The tokens a file is read over are
        // the context's current ones (what theme(context) reports), and a load lands through
        // set_theme like any other - deferred to the next begin, since a frame is declared
        // against the tokens it was begun with.
        static _theme_extension_t _extension(const _context_t *state)
        {
            return {state->share->theme_storage, state->share->theme_storage_size, state->share->theme_fields, state->share->theme_field_count};
        }

        bool theme_save(context_t context, const char *path)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: theme_save: invalid context");
                return false;
            }
            _theme_extension_t extension = _extension(state);
            return _theme_write(theme(context), &extension, path, state);
        }

        bool theme_load(context_t context, const char *path)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: theme_load: invalid context");
                return false;
            }
            theme_t loaded = theme(context);
            _theme_extension_t extension = _extension(state);
            if (!_theme_read(path, &loaded, &extension, state))
            {
                return false;
            }
            set_theme(context, loaded);
            return true;
        }

        bool set_theme_fields(context_t context, void *storage, size_t size, const theme_field_t *fields, uint32_t count, theme_reset_t reset, void *user_data)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: set_theme_fields: invalid context");
                return false;
            }
            if (!_theme_fields_valid("ui: set_theme_fields", storage, size, fields, count))
            {
                return false;
            }
            // The group's: one struct of the app's, whichever window set it.
            _share_t *share = state->share;
            share->theme_storage = storage;
            share->theme_storage_size = size;
            share->theme_fields = fields;
            share->theme_field_count = count;
            share->theme_reset = reset;
            share->theme_reset_user_data = user_data;
            if (reset)
            {
                // The preset in force, so an app never has to seed its own tokens itself.
                lock(share->mutex);
                theme_preset_t preset = share->requested_preset;
                unlock(share->mutex);
                reset(user_data, preset);
            }
            return true;
        }
    } // namespace ui
} // namespace pyco
