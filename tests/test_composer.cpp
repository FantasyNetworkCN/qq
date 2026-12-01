#include "ui/composer.h"

#include <cstdlib>
#include <iostream>

using qq::ui::Composer;

namespace {
void check(bool success, const char *message)
{
    if (!success) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}
}

int main()
{
    Composer editor;
    editor.reset("alpha 中文 beta");
    editor.moveTo(editor.text().size());
    editor.moveTo(editor.previous(editor.caret(), true), true);
    check(editor.selectedText() == "beta", "Shift+word movement selects backwards");
    editor.replace("γ");
    check(editor.text() == "alpha 中文 γ", "Replacement stays at the selection");
    check(editor.undo() && editor.selectedText() == "beta", "Undo restores the selection");
    check(editor.redo() && editor.text() == "alpha 中文 γ", "Redo restores the replacement");
    editor.selectAll();
    check(editor.replace("新") && editor.text() == "新", "Typing replaces Select All");
    check(!editor.canRedo(), "Editing invalidates redo history");

    editor.reset("one two");
    editor.select(editor.wordAt(5));
    check(editor.selectedText() == "two", "Double-clicking a word selects it");
    editor.select(editor.wordAt(3));
    check(editor.selectedText() == " ", "Double-clicking a space does not select a nearby word");
    editor.select({7, 4});
    check(editor.erase(false) && editor.text() == "one ", "Delete removes a reversed selection");

    editor.reset("e\u0301👩‍👩‍👧‍👦🇨🇳");
    check(editor.erase(true) && editor.text() == "e\u0301👩‍👩‍👧‍👦",
          "Backspace removes a flag as one character");
    editor.moveTo(0);
    check(editor.erase(false) && editor.text() == "👩‍👩‍👧‍👦",
          "Delete removes a letter and combining mark together");
    check(editor.erase(false) && editor.text().empty(), "Delete does not split emoji sequences");

    editor.reset();
    editor.replace("a", Composer::Edit::Typing);
    editor.replace("b", Composer::Edit::Typing);
    check(editor.undo() && editor.text().empty(), "Continuous typing undoes as a group");
    check(editor.redo() && editor.text() == "ab", "Redo restores the typing group");
    editor.moveTo(1);
    editor.replace("C", Composer::Edit::Typing);
    check(editor.undo() && editor.text() == "ab" && editor.caret() == 1,
          "Moving the caret starts a separate undo group");
    editor.selectAll();
    editor.replace("r", Composer::Edit::Typing);
    editor.replace("e", Composer::Edit::Typing);
    check(editor.undo() && editor.selectedText() == "ab",
          "Undo restores a replaced selection after typing multiple characters");

    editor.reset();
    check(editor.replace(std::string_view{"a\r\nb\0\xff" "c", 7}) && editor.text() == "a\nbc",
          "Paste normalizes newlines and ignores invalid UTF-8/control characters");
    editor.selectAll();
    check(!editor.replace("\x01") && editor.selectedText() == "a\nbc",
          "A control character must not remove the selection");
    editor.reset(std::string(Composer::maxBytes - 1, 'x') + "e\u0301");
    check(editor.text().size() == Composer::maxBytes - 1,
          "The input limit never truncates a grapheme");
    check(!editor.replace("中") && editor.text().size() == Composer::maxBytes - 1,
          "Oversized insertion does not change the draft");
    editor.selectAll();
    editor.replace("replacement");
    check(editor.text() == "replacement", "Capacity accounts for the replaced selection");
    editor.reset();
    check(!editor.canUndo() && !editor.canRedo(), "A new draft starts with empty history");
}
