#include "Format.h"

#include <QDir>
#include <QLocale>

namespace mira_gui {

QString JoinNames(const std::vector<std::string>& names) {
  QStringList list;
  for (const std::string& name : names) list << QString::fromStdString(name);
  return list.join(", ");
}

QString SizeText(qint64 bytes) {
  return QLocale().formattedDataSize(bytes, 1, QLocale::DataSizeTraditionalFormat);
}

QString HomeRelative(const QString& path) {
  const QString home = QDir::homePath();
  return path == home || path.startsWith(home + "/") ? "~" + path.mid(home.size()) : path;
}

QString ExpandHome(const QString& path) {
  return path == "~" || path.startsWith("~/") ? QDir::homePath() + path.mid(1) : path;
}

QString Counted(qsizetype count, const QString& item, const QString& plural) {
  return QString("%1 %2").arg(count).arg(count == 1         ? item
                                         : plural.isEmpty() ? item + "s"
                                                            : plural);
}

QString CountedOf(qsizetype count, qsizetype of, const QString& item) {
  if (of <= 0) return Counted(count, item);
  return QString("%1 of %2 %3").arg(count).arg(of).arg(item + (of == 1 ? "" : "s"));
}

QString JoinAnd(QStringList items) {
  if (items.size() < 2) return items.join(QString());
  const QString last = items.takeLast();
  return items.join(", ") + " and " + last;
}

}  // namespace mira_gui
