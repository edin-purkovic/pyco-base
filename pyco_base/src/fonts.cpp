// fonts.cpp - the built-in fonts (thirdparty/fonts): TTFs compressed with
// binary_to_compressed_c (-u8), decompressed by the text module on first use. Their own
// translation unit so the arrays stay out of everything else.

#include "internal.h"
#include <font_inter_regular.hpp>
#include <font_jetbrains_mono_regular.hpp>
#include <font_karla_regular.hpp>

namespace pyco
{
    namespace text
    {
        bool _builtin_font_data(font_t font, const char **name, const void **data, uint32_t *size)
        {
            switch (font)
            {
            case font_t::inter:
                *name = "Inter-Regular.ttf";
                *data = InterRegular_compressed_data;
                *size = InterRegular_compressed_size;
                return true;
            case font_t::jetbrains_mono:
                *name = "JetBrainsMono-Regular.ttf";
                *data = JetBrainsMonoRegular_compressed_data;
                *size = JetBrainsMonoRegular_compressed_size;
                return true;
            case font_t::karla:
                *name = "Karla-Regular.ttf";
                *data = KarlaRegular_compressed_data;
                *size = KarlaRegular_compressed_size;
                return true;
            }
            *name = nullptr;
            *data = nullptr;
            *size = 0;
            return false;
        }
    } // namespace text

} // namespace pyco
