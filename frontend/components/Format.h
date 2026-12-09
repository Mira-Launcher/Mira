#pragma once

#include <QString>
#include <QStringList>
#include <string>
#include <vector>

// How the GUI writes counts, sizes and paths, so every label says them alike.
namespace mira_gui {

// "a, b and c".
QString JoinAnd(QStringList items);
// "a, b, c", as a store lists developers or genres.
QString JoinNames(const std::vector<std::string>& names);

// "1 game", "3 games": `count` and `item`, plural unless it's one (`plural`, else `item` + "s").
QString Counted(qsizetype count, const QString& item, const QString& plural = {});
// "3 of 5 games" for `count` out of `of` owned (when `of` is above 0), else "3 games".
QString CountedOf(qsizetype count, qsizetype of, const QString& item);
// A size as every label shows one: "1.8 GB", "12.5 MB".
QString SizeText(qint64 bytes);

// A path as labels show it: "~/Mira/Games" for one in the home folder.
QString HomeRelative(const QString& path);

// A "~" or "~/..." path with the home folder written out; any other path as it is.
QString ExpandHome(const QString& path);

}  // namespace mira_gui
