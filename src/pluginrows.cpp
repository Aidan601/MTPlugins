#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#include "pluginrows.h"
#include "log.h"
#include "qt.h"
#include "theme.h"

// MAP: Resolve (exports), Paint + SizeHint (delegate slots), MakeDelegate, SameShape, Set, Take*

namespace
{
    struct QRect { int x1, y1, x2, y2; };        // inclusive
    struct QSize { int w, h; };
    struct QColor { int spec; unsigned short v[5]; short pad; };
    struct ModelIndex { int row, column; void* item; void* model; };   // item: the QTreeWidgetItem
    // QStyleOption: state +8, rect +16, fontMetrics +32
    constexpr int kStateSelected = 0x8000;

    void  (*p_setIndentation)(void*, int);
    void  (*p_setRootIsDecorated)(void*, bool);
    void  (*p_setItemsExpandable)(void*, bool);
    void  (*p_setFirstColumnSpanned)(void*, bool);
    void* (*p_header)(void*);
    void  (*p_setMinimumSectionSize)(void*, int);
    void  (*p_setStretchLastSection)(void*, bool);
    void  (*p_setSectionResizeMode)(void*, int, int);
    void  (*p_resizeSection)(void*, int, int);
    void  (*p_setVerticalScrollMode)(void*, int);
    void  (*p_setItemWidget)(void*, void*, int, void*);
    void  (*p_setItemDelegateForColumn)(void*, int, void*);
    void  (*p_itemSetFlags)(void*, int);
    void* (*p_viewport)(void*);
    void  (*p_update)(void*);
    void* (*p_grab)(void*, void*, const QRect*);          // QPixmap by hidden pointer
    void* (*p_toImage)(const void*, void*);
    uint32_t (*p_pixel)(const void*, int, int);
    void  (*p_pixmapDtor)(void*);
    void  (*p_imageDtor)(void*);
    void* (*p_imageCtor)(void*);
    bool  (*p_imageLoad)(void*, const unsigned char*, int, const char*);
    void* (*p_imageScaled)(const void*, void*, int, int, int, int);
    void  (*p_painterDrawImage)(void*, const QRect*, const void*);
    void  (*p_painterSetOpacity)(void*, double);
    void* (*p_pixmapFromImage)(void*, const void*, int);
    void  (*p_labelSetPixmap)(void*, const void*);
    void* (*p_delegateCtor)(void*, void*);
    void  (*p_painterSave)(void*);
    void  (*p_painterRestore)(void*);
    const void* (*p_painterFont)(void*);
    void  (*p_painterSetFont)(void*, const void*);
    void  (*p_painterSetPen)(void*, const QColor*);
    void  (*p_painterDrawText)(void*, const QRect*, int, const void*, QRect*);
    void  (*p_painterFillRect)(void*, const QRect*, const QColor*);
    void  (*p_colorSetRgba)(QColor*, unsigned);
    void* (*p_fontCopy)(void*, const void*);
    void  (*p_fontDtor)(void*);
    void  (*p_fontSetBold)(void*, bool);
    void* (*p_metricsCtor)(void*, const void*);
    void  (*p_metricsDtor)(void*);
    int   (*p_metricsHeight)(const void*);
    int   (*p_metricsWidth)(const void*, const void*, int);
    void* (*p_metricsElided)(const void*, void* ret, const void*, int mode, int width, int flags);

    using PaintFn = void (*)(void*, void* painter, const char* option, const ModelIndex* index);
    using SizeFn = QSize* (*)(void*, QSize* ret, const char* option, const ModelIndex* index);
    PaintFn p_basePaint;
    SizeFn  p_baseSize;

    template <typename T> void Get(T& out, const wchar_t* dll, const char* name, bool& ok)
    {
        HMODULE m = GetModuleHandleW(dll);
        out = m ? reinterpret_cast<T>(GetProcAddress(m, name)) : nullptr;
        if (!out) { LOG("pluginrows: missing %S!%s", dll, name); ok = false; }
    }

    bool Resolve()
    {
        bool ok = qt::PanelBound();
        const wchar_t* w = L"Qt5Widgets64r.dll"; const wchar_t* g = L"Qt5Gui64r.dll";
        Get(p_setIndentation, w, "?setIndentation@QTreeView@@QEAAXH@Z", ok);
        Get(p_setRootIsDecorated, w, "?setRootIsDecorated@QTreeView@@QEAAX_N@Z", ok);
        Get(p_setItemsExpandable, w, "?setItemsExpandable@QTreeView@@QEAAX_N@Z", ok);
        Get(p_setFirstColumnSpanned, w, "?setFirstColumnSpanned@QTreeWidgetItem@@QEAAX_N@Z", ok);
        Get(p_header, w, "?header@QTreeView@@QEBAPEAVQHeaderView@@XZ", ok);
        Get(p_setMinimumSectionSize, w, "?setMinimumSectionSize@QHeaderView@@QEAAXH@Z", ok);
        Get(p_setStretchLastSection, w, "?setStretchLastSection@QHeaderView@@QEAAX_N@Z", ok);
        Get(p_setSectionResizeMode, w, "?setSectionResizeMode@QHeaderView@@QEAAXHW4ResizeMode@1@@Z", ok);
        Get(p_resizeSection, w, "?resizeSection@QHeaderView@@QEAAXHH@Z", ok);
        Get(p_setVerticalScrollMode, w, "?setVerticalScrollMode@QAbstractItemView@@QEAAXW4ScrollMode@1@@Z", ok);
        Get(p_setItemWidget, w, "?setItemWidget@QTreeWidget@@QEAAXPEAVQTreeWidgetItem@@HPEAVQWidget@@@Z", ok);
        Get(p_setItemDelegateForColumn, w, "?setItemDelegateForColumn@QAbstractItemView@@QEAAXHPEAVQAbstractItemDelegate@@@Z", ok);
        Get(p_itemSetFlags, w, "?setFlags@QTreeWidgetItem@@QEAAXV?$QFlags@W4ItemFlag@Qt@@@@@Z", ok);
        Get(p_viewport, w, "?viewport@QAbstractScrollArea@@QEBAPEAVQWidget@@XZ", ok);
        Get(p_update, w, "?update@QWidget@@QEAAXXZ", ok);
        Get(p_grab, w, "?grab@QWidget@@QEAA?AVQPixmap@@AEBVQRect@@@Z", ok);
        Get(p_toImage, g, "?toImage@QPixmap@@QEBA?AVQImage@@XZ", ok);
        Get(p_pixel, g, "?pixel@QImage@@QEBAIHH@Z", ok);
        Get(p_pixmapDtor, g, "??1QPixmap@@UEAA@XZ", ok);
        Get(p_imageDtor, g, "??1QImage@@UEAA@XZ", ok);
        Get(p_imageCtor, g, "??0QImage@@QEAA@XZ", ok);
        Get(p_imageLoad, g, "?loadFromData@QImage@@QEAA_NPEBEHPEBD@Z", ok);
        Get(p_imageScaled, g, "?scaled@QImage@@QEBA?AV1@HHW4AspectRatioMode@Qt@@W4TransformationMode@3@@Z", ok);
        Get(p_painterDrawImage, g, "?drawImage@QPainter@@QEAAXAEBVQRect@@AEBVQImage@@@Z", ok);
        Get(p_painterSetOpacity, g, "?setOpacity@QPainter@@QEAAXN@Z", ok);
        Get(p_pixmapFromImage, g, "?fromImage@QPixmap@@SA?AV1@AEBVQImage@@V?$QFlags@W4ImageConversionFlag@Qt@@@@@Z", ok);
        Get(p_labelSetPixmap, w, "?setPixmap@QLabel@@QEAAXAEBVQPixmap@@@Z", ok);
        Get(p_delegateCtor, w, "??0QStyledItemDelegate@@QEAA@PEAVQObject@@@Z", ok);
        Get(p_basePaint, w, "?paint@QStyledItemDelegate@@UEBAXPEAVQPainter@@AEBVQStyleOptionViewItem@@AEBVQModelIndex@@@Z", ok);
        Get(p_baseSize, w, "?sizeHint@QStyledItemDelegate@@UEBA?AVQSize@@AEBVQStyleOptionViewItem@@AEBVQModelIndex@@@Z", ok);
        Get(p_painterSave, g, "?save@QPainter@@QEAAXXZ", ok);
        Get(p_painterRestore, g, "?restore@QPainter@@QEAAXXZ", ok);
        Get(p_painterFont, g, "?font@QPainter@@QEBAAEBVQFont@@XZ", ok);
        Get(p_painterSetFont, g, "?setFont@QPainter@@QEAAXAEBVQFont@@@Z", ok);
        Get(p_painterSetPen, g, "?setPen@QPainter@@QEAAXAEBVQColor@@@Z", ok);
        Get(p_painterDrawText, g, "?drawText@QPainter@@QEAAXAEBVQRect@@HAEBVQString@@PEAV2@@Z", ok);
        Get(p_painterFillRect, g, "?fillRect@QPainter@@QEAAXAEBVQRect@@AEBVQColor@@@Z", ok);
        Get(p_colorSetRgba, g, "?setRgba@QColor@@QEAAXI@Z", ok);
        Get(p_fontCopy, g, "??0QFont@@QEAA@AEBV0@@Z", ok);
        Get(p_fontDtor, g, "??1QFont@@QEAA@XZ", ok);
        Get(p_fontSetBold, g, "?setBold@QFont@@QEAAX_N@Z", ok);
        Get(p_metricsCtor, g, "??0QFontMetrics@@QEAA@AEBVQFont@@@Z", ok);
        Get(p_metricsDtor, g, "??1QFontMetrics@@QEAA@XZ", ok);
        Get(p_metricsHeight, g, "?height@QFontMetrics@@QEBAHXZ", ok);
        Get(p_metricsWidth, g, "?width@QFontMetrics@@QEBAHAEBVQString@@H@Z", ok);
        Get(p_metricsElided, g, "?elidedText@QFontMetrics@@QEBA?AVQString@@AEBV2@W4TextElideMode@Qt@@HH@Z", ok);
        return ok;
    }

    struct Shown
    {
        pluginrows::Row row;
        std::string tile;               // one or two letters
        void* item = nullptr;
        void* cell = nullptr;           // holds the button in column 2
        void* button = nullptr;
        void* slot = nullptr;
    };
    // never destroyed: Qt may paint after this DLL's statics are gone at process exit
    std::vector<Shown>& g_rows = *new std::vector<Shown>;
    void* g_tree = nullptr;
    void* g_header = nullptr;
    void* g_pressed = nullptr;          // the row button of the last click
    bool  g_actionsOn = true;
    std::string g_wanted;               // selection to bring back once its row is listed
    std::string g_current;              // last selected row, the arrow keys may rest on a heading
    std::string g_auto;                 // the row picked because the wanted one was missing
    ModToolsThemeColors g_themed{};     // the theme's own colors, to notice a change
    ModToolsThemeColors g_colors{};     // the same, text adjusted to read on the list as drawn
    constexpr int kCheckColumn = 28, kPad = 6;
    constexpr int kAlignLeftVCenter = 0x0001 | 0x0080, kAlignCenter = 0x0084, kSingleLine = 0x0100;

    struct Picture { pluginrows::Icon bytes; int size = 0; void* image = nullptr; };
    std::vector<Picture>& g_pictures = *new std::vector<Picture>;

    // The icon as a QImage of size x size, decoded once per size. Null for no icon, a damaged one or one over 1024 pixels.
    const void* PictureOf(const pluginrows::Icon& icon, int size)
    {
        if (!icon) return nullptr;
        for (const Picture& p : g_pictures) if (p.bytes == icon && p.size == size) return p.image;
        Picture p{ icon, size, nullptr };
        const unsigned char* b = reinterpret_cast<const unsigned char*>(icon->data());
        auto be32 = [&](size_t at) { return uint32_t(b[at]) << 24 | b[at + 1] << 16 | b[at + 2] << 8 | b[at + 3]; };
        static const unsigned char kPng[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
        if (icon->size() > 33 && memcmp(b, kPng, 8) == 0 && be32(16) - 1 < 1024 && be32(20) - 1 < 1024)
        {
            alignas(8) char full[64] = {};
            p_imageCtor(full);
            if (p_imageLoad(full, b, int(icon->size()), "PNG"))
            {
                p.image = calloc(1, 64);
                p_imageScaled(full, p.image, size, size, 0 /* IgnoreAspectRatio */, 1 /* SmoothTransformation */);
            }
            p_imageDtor(full);
        }
        if (!p.image) LOG("pluginrows: an icon.png could not be read (%zu bytes)", icon->size());
        g_pictures.push_back(p);
        return p.image;
    }

    Shown* RowOf(const void* item)
    {
        for (Shown& s : g_rows) if (s.item == item) return &s;
        return nullptr;
    }

    uint32_t Mix(uint32_t a, uint32_t b, int percentB)
    {
        uint32_t r = 0;
        for (int s = 0; s < 24; s += 8) r |= (((a >> s & 255) * (100 - percentB) + (b >> s & 255) * percentB) / 100) << s;
        return r;
    }
    double Luminance(uint32_t rgb)       // WCAG relative luminance
    {
        double l = 0; const double k[3] = { 0.0722, 0.7152, 0.2126 };
        for (int i = 0; i < 3; ++i) { double c = (rgb >> (8 * i) & 255) / 255.0; l += k[i] * (c <= 0.03928 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4)); }
        return l;
    }
    double Contrast(uint32_t a, uint32_t b) { const double x = Luminance(a) + 0.05, y = Luminance(b) + 0.05; return x > y ? x / y : y / x; }
    uint32_t Readable(uint32_t text, uint32_t back, double ratio)
    {
        const uint32_t to = Contrast(0xFFFFFF, back) > Contrast(0, back) ? 0xFFFFFF : 0;
        for (int i = 0; i < 20 && Contrast(text, back) < ratio; ++i) text = Mix(text, to, 15);
        return text;
    }
    void Pen(void* painter, uint32_t rgb) { QColor c{}; p_colorSetRgba(&c, 0xFF000000u | rgb); p_painterSetPen(painter, &c); }
    void Fill(void* painter, const QRect& r, uint32_t rgb) { QColor c{}; p_colorSetRgba(&c, 0xFF000000u | rgb); p_painterFillRect(painter, &r, &c); }

    // Draws `text` cut with an ellipsis at the right edge, returns the width used.
    int Text(void* painter, const void* metrics, const QRect& r, const std::string& text)
    {
        int room = r.x2 - r.x1 + 1;
        if (room < 8 || text.empty()) return 0;
        qt::QStr s(text), cut;
        p_metricsElided(metrics, &cut, &s, 1 /* Qt::ElideRight */, room, 0);
        p_painterDrawText(painter, &r, kAlignLeftVCenter | kSingleLine, &cut, nullptr);
        return p_metricsWidth(metrics, &cut, -1);
    }

    void Paint(void* self, void* painter, const char* option, const ModelIndex* index)
    {
        p_basePaint(self, painter, option, index);       // selection, hover and focus as the theme draws them
        const Shown* s = RowOf(index->item);
        if (!s) return;
        const ModToolsThemeColors& c = g_colors;
        const pluginrows::Row& row = s->row;
        const bool selected = (*reinterpret_cast<const int*>(option + 8) & kStateSelected) != 0;
        const QRect r = *reinterpret_cast<const QRect*>(option + 16);
        const void* fm = option + 32;
        const int lineH = p_metricsHeight(fm), side = 2 * lineH + 2, top = r.y1 + (r.y2 - r.y1 + 1 - side) / 2;
        const uint32_t main = selected ? c.selectionText : row.faded ? c.textDim : c.text;
        const uint32_t dim = selected ? Mix(c.selectionText, c.selection, 20) : c.textDim;
        uint32_t line = dim;
        if (!selected && row.tone == pluginrows::Tone::Good) line = c.dark ? 0x7fd67f : 0x26692b;
        if (!selected && row.tone == pluginrows::Tone::Warn) line = c.dark ? 0xe0c060 : 0x7a5600;
        if (!selected && row.tone == pluginrows::Tone::Bad) line = c.dark ? 0xff8a8a : 0xb3261e;

        p_painterSave(painter);
        alignas(8) char bold[16] = {}, boldFm[8] = {};
        p_fontCopy(bold, p_painterFont(painter));
        alignas(8) char plain[16] = {};
        p_fontCopy(plain, bold);
        p_fontSetBold(bold, true);
        p_metricsCtor(boldFm, bold);

        QRect tile{ r.x1 + kPad, top, r.x1 + kPad + side - 1, top + side - 1 };
        p_painterSetFont(painter, bold);
        if (const void* picture = PictureOf(row.icon, side))
        {
            if (row.faded) p_painterSetOpacity(painter, 0.45);
            p_painterDrawImage(painter, &tile, picture);
            p_painterSetOpacity(painter, 1.0);
        }
        else
        {
            Fill(painter, tile, c.border);
            QRect inner{ tile.x1 + 1, tile.y1 + 1, tile.x2 - 1, tile.y2 - 1 };
            Fill(painter, inner, c.button);
            Pen(painter, row.faded ? c.textDim : c.text);
            qt::QStr t(s->tile);
            p_painterDrawText(painter, &inner, kAlignCenter | kSingleLine, &t, nullptr);
        }

        QRect one{ tile.x2 + 1 + kPad + 2, top, r.x2 - kPad, top + lineH }, two{ one.x1, top + lineH + 1, one.x2, top + side };
        if (row.line.empty()) one.y2 = top + side - 1;       // centered when it is the only line
        Pen(painter, main);
        int used = Text(painter, boldFm, one, row.title);
        p_painterSetFont(painter, plain);
        one.x1 += used + 6;
        Pen(painter, dim);
        Text(painter, fm, one, row.meta);
        Pen(painter, line);
        Text(painter, fm, two, row.line);
        p_metricsDtor(boldFm); p_fontDtor(bold); p_fontDtor(plain);
        p_painterRestore(painter);
    }

    QSize* SizeHint(void* self, QSize* ret, const char* option, const ModelIndex* index)
    {
        p_baseSize(self, ret, option, index);
        if (RowOf(index->item)) ret->h = (std::max)(ret->h, 2 * p_metricsHeight(option + 32) + 14);
        return ret;
    }

    // A QStyledItemDelegate with a copied vtable, its paint and sizeHint slots found by the exported addresses.
    void* MakeDelegate(void* parent)
    {
        constexpr int kSlots = 32;
        static void* vt[kSlots + 1] = {};        // [0] is the RTTI pointer in front of the table
        void* d = qt::New(64);
        p_delegateCtor(d, parent);
        void*** vptr = reinterpret_cast<void***>(d);
        if (!vt[0])
        {
            memcpy(vt, *vptr - 1, sizeof vt);
            int found = 0;
            for (int i = 1; i <= kSlots; ++i)
            {
                if (vt[i] == reinterpret_cast<void*>(p_basePaint)) { vt[i] = reinterpret_cast<void*>(&Paint); found |= 1; }
                else if (vt[i] == reinterpret_cast<void*>(p_baseSize)) { vt[i] = reinterpret_cast<void*>(&SizeHint); found |= 2; }
            }
            if (found != 3) LOG("pluginrows: delegate slots not found (%d), rows show no text", found);
        }
        *vptr = vt + 1;
        return d;
    }

    std::string Tile(const std::string& title)
    {
        std::string t;
        bool start = true;
        for (char ch : title)
        {
            if (!isalnum(static_cast<unsigned char>(ch))) { start = true; continue; }
            if (start && t.size() < 2) t += char(toupper(static_cast<unsigned char>(ch)));
            start = false;
        }
        return t.empty() ? "?" : t;
    }

    void PressThunk(void* widget, void**) { g_pressed = widget; }

    void* MakeButton(Shown& s)
    {
        void* cell = s.cell = qt::Widget(nullptr);
        qt::SetObjectName(cell, "PluginRowCell");
        qt::SetStyleSheet(cell, "QWidget#PluginRowCell { background: transparent; }");
        void* box = qt::HBox();
        qt::LayoutMargins(box, 2, 2, kPad, 2);
        s.button = qt::PushButton(s.row.action.c_str(), cell);
        qt::NoAutoDefault(s.button);
        qt::BoxAddWidget(box, s.button);
        qt::SetLayout(cell, box);
        qt::SetEnabled(s.button, g_actionsOn);
        s.slot = qt::Connect(s.button, qt::Signal::ButtonClicked, PressThunk, s.button);
        return cell;
    }

    bool SameShape(const std::vector<pluginrows::Row>& rows)
    {
        if (rows.size() != g_rows.size()) return false;
        for (size_t i = 0; i < rows.size(); ++i)
        {
            const pluginrows::Row& a = rows[i]; const pluginrows::Row& b = g_rows[i].row;
            if (a.name != b.name || a.group != b.group || a.action != b.action || a.checkable != b.checkable) return false;
        }
        return true;
    }

    // List and selection background as the theme draws them: a sheet may use gradients its palette does not name.
    void SampleBackgrounds(uint32_t& list, uint32_t& selection)
    {
        void* probe = qt::TreeWidget(1, g_tree);
        if (!probe) return;
        qt::TreeSetCurrent(probe, qt::TreeAddItem(probe, nullptr, " "));
        qt::SetVisible(probe, false);
        qt::Resize(probe, 60, 200);
        alignas(8) char pixmap[64] = {}, image[64] = {};
        const QRect all{ 0, 0, -2, -2 };                 // Qt's default argument, the whole widget
        p_grab(probe, pixmap, &all);
        p_toImage(pixmap, image);
        list = p_pixel(image, 20, 100) & 0xFFFFFF;
        selection = p_pixel(image, 50, 9) & 0xFFFFFF;
        p_imageDtor(image); p_pixmapDtor(pixmap);
        qt::DeleteLater(probe);
    }
}

namespace pluginrows
{
    void* Build(void* parent)
    {
        if (!Resolve()) return nullptr;
        g_tree = qt::TreeWidget(3, parent);
        qt::SetObjectName(g_tree, "PluginsList");
        p_setIndentation(g_tree, 0);
        p_setRootIsDecorated(g_tree, false);
        p_setItemsExpandable(g_tree, false);
        p_setVerticalScrollMode(g_tree, 1 /* ScrollPerPixel */);
        g_header = p_header(g_tree);
        p_setMinimumSectionSize(g_header, 1);
        p_setStretchLastSection(g_header, false);
        p_setSectionResizeMode(g_header, 0, 2 /* Fixed */);
        p_setSectionResizeMode(g_header, 1, 1 /* Stretch */);
        p_setSectionResizeMode(g_header, 2, 3 /* ResizeToContents */);
        p_setItemDelegateForColumn(g_tree, 1, MakeDelegate(g_tree));
        RefreshColors();
        return g_tree;
    }

    void ShowIcon(void* label, const Icon& icon, int size)
    {
        const void* picture = PictureOf(icon, size);
        if (picture)
        {
            alignas(8) char pixmap[64] = {};
            p_pixmapFromImage(pixmap, picture, 0);
            p_labelSetPixmap(label, pixmap);
            p_pixmapDtor(pixmap);
        }
        qt::SetVisible(label, picture != nullptr);
    }

    void RefreshColors()
    {
        ModToolsThemeColors c{};
        c.size = sizeof c;
        if (!g_tree || !theme::Colors(c) || memcmp(&c, &g_themed, sizeof c) == 0) return;
        g_themed = c;
        SampleBackgrounds(c.base, c.selection);
        c.text = Readable(c.text, c.base, 6);
        c.textDim = Readable(c.textDim, c.base, 4.5);
        if (Contrast(c.selectionText, c.selection) < 3) c.selectionText = Contrast(0xFFFFFF, c.selection) > Contrast(0, c.selection) ? 0xFFFFFF : 0;
        LOG("pluginrows: list #%06x, selection #%06x with text #%06x", c.base, c.selection, c.selectionText);
        g_colors = c;
        // some sheets paint hovered rows in the accent color, where the row text would not read
        char sheet[200];
        snprintf(sheet, sizeof sheet, "#PluginsList::item:hover:!selected { background-color: #%06x; color: #%06x; }", Mix(c.base, c.text, 12), c.text);
        qt::SetStyleSheet(g_tree, sheet);
        p_update(p_viewport(g_tree));
    }

    void Set(const std::vector<Row>& rows)
    {
        if (!g_tree) return;
        if (SameShape(rows))
        {
            for (size_t i = 0; i < rows.size(); ++i)
            {
                g_rows[i].row = rows[i];
                g_rows[i].tile = Tile(rows[i].title);
                if (rows[i].checkable) qt::TreeSetItemChecked(g_rows[i].item, rows[i].checked);
            }
            p_update(p_viewport(g_tree));
            return;
        }
        const std::string now = Current();
        if (!g_wanted.empty() && !now.empty() && now != g_auto) g_wanted.clear();     // the user picked another row since
        const std::string keep = g_wanted.empty() ? now : g_wanted;
        g_pressed = nullptr;
        // Qt only posts a deleteLater for item widgets, which never runs in Radiant
        for (Shown& s : g_rows)
            if (s.cell) { qt::DisarmSlot(s.slot); qt::SetVisible(s.cell, false); qt::DeleteLater(s.cell); }
        g_rows.clear();
        g_current.clear();
        qt::TreeClear(g_tree);
        bool checks = false;
        for (const Row& r : rows) checks |= r.checkable;
        p_resizeSection(g_header, 0, checks ? kCheckColumn : 1);
        g_rows.reserve(rows.size());
        void* group = nullptr;
        for (size_t i = 0; i < rows.size(); ++i)
        {
            if (!group || rows[i].group != rows[i - 1].group)
            {
                group = qt::TreeAddItem(g_tree, nullptr, rows[i].group.c_str());
                p_itemSetFlags(group, 32 /* ItemIsEnabled */);      // disabled would disable its rows too
                p_setFirstColumnSpanned(group, true);
            }
            g_rows.push_back({ rows[i], Tile(rows[i].title) });
            Shown& s = g_rows.back();
            s.item = qt::TreeAddItem(g_tree, group, "");
            if (s.row.checkable) { qt::TreeSetItemCheckable(s.item, true); qt::TreeSetItemChecked(s.item, s.row.checked); }
            if (!s.row.action.empty()) p_setItemWidget(g_tree, s.item, 2, MakeButton(s));
        }
        for (int i = 0; i < qt::TreeChildCount(g_tree, nullptr); ++i) qt::TreeSetExpanded(qt::TreeChild(g_tree, nullptr, i), true);
        Select(keep);
        g_auto.clear();
        if (!Current().empty() || g_rows.empty()) return;
        const std::string want = g_wanted;
        Select(g_auto = g_rows[0].row.name);
        g_wanted = want;
    }

    void EnableActions(bool on)
    {
        if (on == g_actionsOn) return;
        g_actionsOn = on;
        for (Shown& s : g_rows) if (s.button) qt::SetEnabled(s.button, on);
    }

    std::string Current()
    {
        const Shown* s = g_tree ? RowOf(qt::TreeCurrentItem(g_tree)) : nullptr;
        if (s) g_current = s->row.name;
        for (const Shown& r : g_rows) if (r.row.name == g_current) return g_current;
        return "";
    }

    void Select(const std::string& name)
    {
        g_wanted = name;
        for (Shown& s : g_rows)
            if (_stricmp(s.row.name.c_str(), name.c_str()) == 0) { qt::TreeSetCurrent(g_tree, s.item); g_wanted.clear(); return; }
    }

    bool TakeToggle(std::string& name, bool& on)
    {
        for (Shown& s : g_rows)
        {
            if (!s.row.checkable) continue;
            bool now = qt::TreeItemChecked(s.item);
            if (now == s.row.checked) continue;
            s.row.checked = now;
            name = s.row.name; on = now;
            return true;
        }
        return false;
    }

    bool TakeAction(std::string& name)
    {
        void* w = g_pressed;
        g_pressed = nullptr;
        for (Shown& s : g_rows) if (w && s.button == w) { name = s.row.name; return true; }
        return false;
    }
}
