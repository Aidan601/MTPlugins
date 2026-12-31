#pragma once
#include <memory>
#include <string>
#include <vector>

// The list of the Plugins window: a stock QTreeWidget (group headings, check boxes, a button per row) whose text column
// is drawn here in the theme's colors. Main thread only.
namespace pluginrows
{
    enum class Tone { Dim, Good, Warn, Bad };
    using Icon = std::shared_ptr<const std::string>;   // the bytes of a PNG, null = none
    struct Row
    {
        std::string name;               // identifier
        std::string group;              // heading above the row, rows of one group come together
        std::string title, meta, line;  // bold name, version and author behind it, second line
        std::string action;             // button text, "" = no button
        Tone tone = Tone::Dim;          // color of the second line
        bool checkable = false, checked = false;
        bool faded = false;             // installed but switched off
        Icon icon;                      // drawn in place of the initials
    };

    void* Build(void* parent);                       // null when Qt lacks something it needs
    void  Set(const std::vector<Row>& rows);         // keeps the selection and the scroll position where it can
    void  EnableActions(bool on);
    void  RefreshColors();                           // redraws after a theme change
    void  ShowIcon(void* label, const Icon& icon, int size);   // a QLabel, hidden without an icon
    std::string Current();                           // "" = nothing selected
    void  Select(const std::string& name);           // also remembered for a row that comes with the next Set
    bool  TakeToggle(std::string& name, bool& on);   // a check box the user changed
    bool  TakeAction(std::string& name);             // a row button the user pressed
}
