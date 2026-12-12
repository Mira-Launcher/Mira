#include "SourceText.h"

#include <QLabel>
#include <QStyle>

#include "../app/ErrorHelp.h"
#include "../components/Format.h"
#include "../components/Text.h"
#include "Sources.h"

namespace mira_gui {

SourceCopy CopyFor(const std::string& id) {
  if (id == "local") {
    return {
        "Games from no store or launcher: found in your library folders, added by hand, or from "
        "your app menu.",
        "", "Scan library folders"};
  }
  if (id == "steam") {
    return {"Your installed Steam games. Steam itself still installs and updates them.", "",
            "Scan Steam library"};
  }
  if (id == "epic") {
    return {"Epic Games Store, through Legendary. Games run through Mira's own Wine/Proton.",
            "Legendary", "Import installed games"};
  }
  if (id == "gog") {
    return {"GOG, through gogdl. Games install into your games folder.", "gogdl",
            "Import installed games"};
  }
  if (id == "itch") {
    return {"itch.io, through butler.", "butler", "Import installed games"};
  }
  if (id == "amazon") {
    return {"Amazon Games, through nile", "nile", "Import installed games"};
  }
  if (id == "humble") {
    return {"Humble Bundle purchases, through humble-cli. Downloads land in your games folder.",
            "humble-cli", ""};
  }
  if (id == "free") {
    return {"Good games that are free for good, picked by Mira. Install one and play.", "", ""};
  }
  if (id == "battlenet") {
    return {"Battle.net runs in its own Wine prefix. Games you install in it show up here.", "",
            "Import installed games"};
  }
  if (id == "ubisoft") {
    return {"Ubisoft Connect runs in its own Wine prefix. Games you install in it show up here.",
            "", "Import installed games"};
  }
  if (id == "office") {
    return {
        "Word, Excel, PowerPoint and the other Microsoft 365 apps, in their own Wine prefix. They "
        "show up under Apps. Sign in to your Microsoft account in any app; it needs a Microsoft "
        "365 subscription.",
        "", "Import installed apps", "app"};
  }
  if (id == "adobe") {
    return {
        "Photoshop, Illustrator and the other Creative Cloud apps, in their own Wine prefix on "
        "AdobeWine by le-birnes. "
        "Install them from Creative Cloud and they show up under Apps. It needs an Adobe account.",
        "", "Import installed apps", "app"};
  }
  if (id == "fusion" || id == "autocad" || id == "inventor" || id == "3dsmax" || id == "revit") {
    return {
        "Runs in its own Wine prefix. Sign in to your Autodesk account in the app; it needs a "
        "subscription "
        "or a free licence.",
        "", "", "app"};
  }
  if (id == "quickbooks") {
    return {"Runs in its own Wine prefix, from your own installer and licence.", "", "", "app"};
  }
  if (const SourceInfo* source = FindSourceInfo(QString::fromStdString(id));
      source != nullptr && source->kind == SourceInfo::Kind::Emulator) {
    return {QString("Plays %1 games you add: pick them or drop them here, or put them in its games "
                    "folder. Mira "
                    "sets %2 up for you.")
                .arg(PlaysText(*source), source->name),
            "", "Add games"};
  }
  if (id == "vortex" || id == "mo2") {
    const QString name = id == "vortex" ? "Vortex" : "Mod Organizer 2";
    return {
        "Mods your Windows games. Mira downloads " + name +
            " and runs it in each game's own prefix, where it "
            "sees the game as the game does. Add it to a game, then open it from that game's page.",
        "", "Add to games"};
  }
  if (id == "ea") {
    return {"The EA app runs in its own Wine prefix. Games you install in it show up here.", "",
            "Import installed games"};
  }
  if (id == "heroic") {
    return {
        "The Epic, GOG, Amazon and sideloaded games Heroic installed, run in Heroic's prefixes. "
        "Nothing is moved; they stay playable in Heroic too.",
        "", "Import installed games"};
  }
  return {"Lutris's Wine and native games. Nothing is moved; they stay playable in Lutris too.", "",
          "Import installed games"};
}

void ShowLine(QLabel* label, const QString& text, TextStyle style) {
  SetTextStyle(label, style);
  label->setText(text);
  label->setVisible(!text.isEmpty());
}

void ShowError(QLabel* label, const QString& what, const ApiError& error) {
  QString text = error_help::Describe(error);
  if (!text.isEmpty()) text[0] = text[0].toUpper();
  // "Could not list your games" is a sentence of its own before mirad's.
  const bool ended = what.isEmpty() || what.endsWith('.') || what.endsWith(':');
  ShowLine(label, (what + (ended || text.isEmpty() ? " " : ". ") + text).trimmed(), text::kError);
}

QString ImportOutcome(int added, int updated, const QString& item) {
  if (added == 0 && updated == 0) return QString("No new %1s found").arg(item);
  if (added == 0) return QString("No new %1s; %2 updated").arg(item).arg(updated);
  return "Added " + Counted(added, item);
}

QString CountedHeading(const QString& text, int count) {
  return count > 0 ? QString("%1  <span style='font-weight:400; opacity:0.6'>%2</span>")
                         .arg(text)
                         .arg(count)
                   : text;
}

}  // namespace mira_gui
