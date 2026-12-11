#include "Theme.h"

#include <QAbstractSpinBox>
#include <QApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QHash>
#include <QLineEdit>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPointer>
#include <QProxyStyle>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStyle>
#include <QStyleFactory>
#include <QStyleHints>
#include <QTimer>
#include <QWidget>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <toml.hpp>
#include <utility>
#include <vector>

namespace mira_gui::theme {
namespace {

Tokens g_tokens;
Tokens g_theme_tokens;  // parsed theme, before g_overrides is layered on
Overrides g_overrides;
QString g_name = "auto";
QString g_resolved = "mira-dark";
bool g_applied = false;
// From the desktop's portal (SetDesktopAppearance).
std::optional<QColor> g_desktop_accent;
std::optional<Qt::ColorScheme> g_desktop_scheme;
bool g_hidden_mode = false;

}  // namespace

QColor Mix(const QColor& from, const QColor& to, double amount) {
  return QColor::fromRgbF(from.redF() + (to.redF() - from.redF()) * amount,
                          from.greenF() + (to.greenF() - from.greenF()) * amount,
                          from.blueF() + (to.blueF() - from.blueF()) * amount, from.alphaF());
}

QColor Page(const Tokens& tokens) {
  return tokens.window.lightnessF() < 0.5 ? Mix(tokens.window, Qt::black, 0.17)
                                          : Mix(tokens.window, tokens.border, 0.18);
}

namespace {

// "#rrggbb" and "#rrggbbaa", in CSS order, because that is the order anyone
// writing a theme by hand will reach for. (QColor's own "#aarrggbb" puts
// alpha first, which silently turns a translucent panel into a tinted one.)
QColor ParseColor(const std::string& text, const QColor& fallback) {
  const QString value = QString::fromStdString(text).trimmed();
  if (value.size() == 9 && value.startsWith('#')) {
    bool ok = false;
    const uint rgba = value.mid(1).toUInt(&ok, 16);
    if (!ok) return fallback;
    return QColor((rgba >> 24) & 0xFF, (rgba >> 16) & 0xFF, (rgba >> 8) & 0xFF, rgba & 0xFF);
  }
  const QColor parsed(value);
  return parsed.isValid() ? parsed : fallback;
}

// Where a user's own themes live, following the same env-var-then-XDG rule as
// the socket path (client/Transport.cpp).
std::filesystem::path UserThemeDir() {
  const char* config_home = std::getenv("XDG_CONFIG_HOME");
  if (config_home != nullptr && *config_home != '\0') {
    return std::filesystem::path(config_home) / "mira" / "themes";
  }
  const char* home = std::getenv("HOME");
  const std::filesystem::path base = home != nullptr && *home != '\0' ? home : ".";
  return base / ".config" / "mira" / "themes";
}

QString BundledPath(const QString& name) {
  return QString(":/themes/%1.toml").arg(name);
}

QString UserPath(const QString& name) {
  return QString::fromStdString((UserThemeDir() / (name.toStdString() + ".toml")).string());
}

// A file's text, or empty if it isn't there.
std::string ReadText(const QString& path) {
  QFile file(path);
  return file.open(QIODevice::ReadOnly | QIODevice::Text) ? file.readAll().toStdString()
                                                          : std::string();
}

// Every key is optional: a value that is missing, misspelled or of the wrong
// type leaves that token at its default rather than failing the whole file, so
// a half-written theme still produces a usable window.
Tokens ParseTokens(const std::string& text, Tokens tokens = {}) {
  toml::parse_result parsed = toml::parse(text);
  if (!parsed) return tokens;
  const toml::table& table = parsed.table();

  auto color = [&table](const char* key, QColor& out) {
    if (const auto value = table[key].value<std::string>()) out = ParseColor(*value, out);
  };
  auto number = [&table](const char* key, int& out) {
    if (const auto value = table[key].value<int64_t>()) out = static_cast<int>(*value);
  };

  color("window", tokens.window);
  color("surface", tokens.surface);
  color("surface_alt", tokens.surface_alt);
  color("border", tokens.border);
  color("text", tokens.text);
  color("text_muted", tokens.text_muted);
  color("accent", tokens.accent);
  color("on_accent", tokens.on_accent);
  color("accent_hidden", tokens.accent_hidden);
  color("running", tokens.running);
  color("success", tokens.success);
  color("warning", tokens.warning);
  color("error", tokens.error);
  color("info", tokens.info);
  color("status_ready", tokens.status_ready);
  color("status_setting_up", tokens.status_setting_up);
  color("status_missing", tokens.status_missing);
  color("status_not_set_up", tokens.status_not_set_up);
  color("tile_placeholder", tokens.tile_placeholder);

  number("scrim_alpha", tokens.scrim_alpha);
  number("modal_scrim_alpha", tokens.modal_scrim_alpha);
  number("art_card_alpha", tokens.art_card_alpha);
  number("radius_panel", tokens.radius_panel);
  number("radius_control", tokens.radius_control);
  number("radius_tile", tokens.radius_tile);
  number("font_size_small", tokens.font_size_small);
  number("font_size_heading", tokens.font_size_heading);
  number("placeholder_saturation", tokens.placeholder_saturation);
  number("placeholder_value", tokens.placeholder_value);
  number("tile_spacing", tokens.tile_spacing);
  number("grid_margin", tokens.grid_margin);
  if (const auto value = table["system_colors"].value<bool>()) tokens.system_colors = *value;

  return tokens;
}

std::vector<std::function<void(QWidget*)>> g_polish_hooks;
bool g_see_through_popups = false;

// Fusion rather than the desktop's own style: ours is the only palette and stylesheet in play, and
// Breeze/Adwaita would otherwise keep drawing the parts our QSS doesn't name, which is what
// "half-themed" looks like. Its dotted focus frame is left out: the focus ring marks focus.
class AppStyle : public QProxyStyle {
 public:
  AppStyle() : QProxyStyle(QStyleFactory::create("Fusion")) {}

  void drawPrimitive(PrimitiveElement element, const QStyleOption* option, QPainter* painter,
                     const QWidget* widget) const override {
    if (element == PE_FrameFocusRect) return;
    // A dropdown's list draws its own rounded box (base.qss), so the window around it draws no
    // square menu panel.
    if (element == PE_PanelMenu && widget != nullptr &&
        widget->inherits("QComboBoxPrivateContainer"))
      return;
    QProxyStyle::drawPrimitive(element, option, painter, widget);
  }

  void polish(QWidget* widget) override {
    QProxyStyle::polish(widget);
    // A spin box ignores the stylesheet's padding, so its text would sit against the left edge
    // while a line edit's is indented. The same 8 px, less the inner edit's own 2.
    if (auto* spin = qobject_cast<QAbstractSpinBox*>(widget)) {
      if (auto* edit = spin->findChild<QLineEdit*>()) edit->setTextMargins(6, 0, 0, 0);
    }
    // A popup's rounded corners show what's under it, not the square of its own window. Before its
    // window is made, as polishing comes first when it's shown.
    if (g_see_through_popups &&
        (widget->windowType() == Qt::Popup || widget->windowType() == Qt::ToolTip) &&
        !widget->testAttribute(Qt::WA_WState_Created))
      widget->setAttribute(Qt::WA_TranslucentBackground);
    for (const auto& hook : g_polish_hooks) hook(widget);
  }
  using QProxyStyle::polish;
};

// Set once: with a stylesheet, QApplication::style() is Qt's stylesheet wrapper around ours, and
// setting it again would repolish every widget. The application deletes it on exit.
QPointer<QStyle> g_app_style;

void UseFusion() {
  if (g_app_style != nullptr) return;
  g_app_style = new AppStyle;
  QApplication::setStyle(g_app_style);
}

// The desktop's palette (KDE's color scheme, for one), or none when the platform gives
// Qt only the style's stock palette. Read once and again when the desktop's theme changes.
std::optional<QPalette> g_system_palette;
bool g_system_palette_read = false;

void ReadSystemPalette() {
  UseFusion();
  // Qt has no public getter for it once an app sets its own, but resolves an app palette with no
  // roles set against it.
  QPalette blank;
  blank.setResolveMask(0);
  QApplication::setPalette(blank);
  const QPalette system = QGuiApplication::palette();
  const QPalette stock = QApplication::style()->standardPalette();
  g_system_palette_read = true;
  g_system_palette = std::nullopt;
  for (const QPalette::ColorRole role : {QPalette::Window, QPalette::Base, QPalette::Highlight}) {
    if (system.color(role) != stock.color(role)) g_system_palette = system;
  }
}

const std::optional<QPalette>& SystemPalette() {
  if (!g_system_palette_read) ReadSystemPalette();
  return g_system_palette;
}

}  // namespace

Tokens WithSystemColors(Tokens tokens, const std::optional<QPalette>& system,
                        std::optional<QColor> accent) {
  if (system) {
    tokens.accent = system->color(QPalette::Highlight);
    tokens.on_accent = system->color(QPalette::HighlightedText);
    const QColor window = system->color(QPalette::Window);
    if ((window.lightness() < 128) == (tokens.window.lightness() < 128)) {
      tokens.window = window;
      tokens.text = system->color(QPalette::WindowText);
      // Panels sit a step lighter than the window, as in Mira's own themes; a dark desktop's view
      // color is darker than its window, which would sink them.
      const QColor base = system->color(QPalette::Base);
      tokens.surface =
          base.lightness() > window.lightness() ? base : Mix(window, tokens.text, 0.06);
      tokens.surface_alt = Mix(tokens.surface, tokens.text, 0.06);
      tokens.border = Mix(window, tokens.text, 0.16);
      tokens.text_muted = Mix(tokens.text, window, 0.4);
      tokens.tile_placeholder = tokens.surface_alt;
    }
  }
  if (accent && accent->isValid() && tokens.accent != *accent) {
    tokens.accent = *accent;
    // Text on it is dark only where the accent is light enough that white wouldn't read.
    const double luminance =
        0.299 * accent->redF() + 0.587 * accent->greenF() + 0.114 * accent->blueF();
    tokens.on_accent = luminance > 0.6 ? QColor(20, 20, 20) : QColor(255, 255, 255);
  }
  return tokens;
}

namespace {
constexpr qreal kFallbackPoints = 10;
// The size base.qss's pixel sizes and the code's TextPx values were picked at.
constexpr qreal kTunedPoints = 11;
qreal g_styled_points = 0;  // TextPoints() when Restyle last ran
}  // namespace

QFont DesktopFont() {
  return QFontDatabase::systemFont(QFontDatabase::GeneralFont);
}

qreal TextPoints() {
  if (g_overrides.text_points) return *g_overrides.text_points;
  const qreal desktop = DesktopFont().pointSizeF();
  return desktop > 0 ? desktop : kFallbackPoints;
}

int TextPx(int px) {
  return std::max(1, qRound(px * TextPoints() / kTunedPoints));
}

namespace {

QFont TextFont() {
  QFont font = DesktopFont();
  font.setPointSizeF(TextPoints());
  return font;
}

void KeepFont() {
  const QFont font = TextFont();
  // The classes the platform theme gives a font of their own (QApplicationPrivate's map).
  static const char* const kClasses[] = {
      "QLabel",      "QPushButton", "QToolButton",       "QAbstractItemView", "QMenu",
      "QHeaderView", "QTabBar",     "QComboBoxListView", "QGroupBox"};
  const bool stale =
      QApplication::font() != font || std::ranges::any_of(kClasses, [&font](const char* name) {
        return QApplication::font(name) != font;
      });
  if (stale) QApplication::setFont(font);  // also clears every class's font
}

// A theme by name: the bundled one of that name if there is one, then the user's file of that
// name over it, key by key, then the desktop's colors if it asks for them.
Tokens ReadTokens(const QString& name) {
  Tokens tokens;
  if (const std::string bundled = ReadText(BundledPath(name)); !bundled.empty())
    tokens = ParseTokens(bundled);
  if (const std::string user = ReadText(UserPath(name)); !user.empty())
    tokens = ParseTokens(user, tokens);
  if (tokens.system_colors) tokens = WithSystemColors(tokens, SystemPalette(), g_desktop_accent);
  return tokens;
}

// A checkbox's tick and a combo's chevron cannot be shapes in the stylesheet,
// Qt takes only an image for a sub-control like that. They are drawn here, in
// the theme's own colors, and cached as PNG rather than SVG so nothing depends
// on the qtsvg image plugin being present (it is not something the AppImage can
// count on bundling).
QString GlyphPath(const QString& kind, const QColor& color) {
  const QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/glyphs";
  QDir().mkpath(dir);
  // The color is in the name because Qt caches an image by its path, and two
  // themes' chevrons would otherwise be the same file.
  const QString path = QString("%1/%2-%3.png").arg(dir, kind, color.name(QColor::HexArgb).mid(1));
  if (QFile::exists(path)) return path;

  constexpr int kSize = 32;  // 2x the 16px the stylesheet asks for
  QImage image(kSize, kSize, QImage::Format_ARGB32_Premultiplied);
  image.fill(Qt::transparent);
  QPainter painter(&image);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setPen(
      QPen(color, kind == "check" ? 4.0 : 3.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
  QPainterPath stroke;
  if (kind == "check") {
    stroke.moveTo(8, 17);
    stroke.lineTo(13.5, 22.5);
    stroke.lineTo(24, 10);
  } else if (kind == "chevron_up") {
    stroke.moveTo(9, 20);
    stroke.lineTo(16, 13);
    stroke.lineTo(23, 20);
  } else {
    stroke.moveTo(9, 13);
    stroke.lineTo(16, 20);
    stroke.lineTo(23, 13);
  }
  painter.drawPath(stroke);
  painter.end();
  return image.save(path, "PNG") ? path : QString();
}

QHash<QString, QString> QssValues(const Tokens& tokens) {
  QHash<QString, QString> values{
      {"window", ColorToQss(tokens.window)},
      {"surface", ColorToQss(tokens.surface)},
      {"surface_alt", ColorToQss(tokens.surface_alt)},
      {"border", ColorToQss(tokens.border)},
      {"text", ColorToQss(tokens.text)},
      {"text_muted", ColorToQss(tokens.text_muted)},
      {"accent", ColorToQss(tokens.accent)},
      {"on_accent", ColorToQss(tokens.on_accent)},
      {"running", ColorToQss(tokens.running)},
      {"success", ColorToQss(tokens.success)},
      {"warning", ColorToQss(tokens.warning)},
      {"error", ColorToQss(tokens.error)},
      {"info", ColorToQss(tokens.info)},
  };
  QColor accent_soft = tokens.accent;
  accent_soft.setAlphaF(0.3);
  values.insert("accent_soft", ColorToQss(accent_soft));
  // Over the whole window while files are dragged onto it, the library still faintly behind.
  QColor window_veil = tokens.window;
  window_veil.setAlpha(220);
  values.insert("window_veil", ColorToQss(window_veil));
  // A filled button's hover and press: a step lighter and a step darker.
  values.insert("accent_hover", ColorToQss(Mix(tokens.accent, Qt::white, 0.12)));
  values.insert("accent_pressed", ColorToQss(Mix(tokens.accent, Qt::black, 0.15)));
  values.insert("error_hover", ColorToQss(Mix(tokens.error, Qt::white, 0.12)));
  values.insert("error_pressed", ColorToQss(Mix(tokens.error, Qt::black, 0.15)));
  values.insert("page", ColorToQss(Page(tokens)));
  // The top bar shows what's behind it (the sidebar column, then the page), except that hidden mode
  // tints its part over the page with the (then purple) accent, so it's plain which mode this is.
  values.insert("top_bar",
                g_hidden_mode ? ColorToQss(Mix(Page(tokens), tokens.accent, 0.22)) : "transparent");
  values.insert("top_bar_border",
                g_hidden_mode ? ColorToQss(Mix(tokens.border, tokens.accent, 0.6)) : "transparent");
  values.insert("hidden_note", ColorToQss(Mix(tokens.text, tokens.accent, 0.35)));
  // A card's opened row and its list items: a step from the card toward the window.
  values.insert("surface_sunken", ColorToQss(Mix(tokens.surface, tokens.window, 0.45)));
  QColor art_card = tokens.surface;
  art_card.setAlpha(std::clamp(tokens.art_card_alpha, 0, 255));
  values.insert("surface_over_art", ColorToQss(art_card));
  values.insert("radius_card", QString("%1px").arg(tokens.radius_panel + 4));
  // A row ending a card, inside its 1px border.
  values.insert("radius_card_inner", QString("%1px").arg(tokens.radius_panel + 3));
  // Faint washes behind a note or a mark, still readable under text.
  for (const auto& [name, color] :
       {std::pair{"accent_faint", tokens.accent}, std::pair{"info_faint", tokens.info},
        std::pair{"success_faint", tokens.success}}) {
    QColor faint = color;
    faint.setAlphaF(0.14);
    values.insert(name, ColorToQss(faint));
  }
  values.insert("radius_panel", QString("%1px").arg(tokens.radius_panel));
  values.insert("radius_control", QString("%1px").arg(tokens.radius_control));
  values.insert("font_size_small", QString("%1px").arg(tokens.font_size_small));
  values.insert("font_size_heading", QString("%1px").arg(tokens.font_size_heading));
  values.insert("check_glyph", QString("url(%1)").arg(GlyphPath("check", tokens.on_accent)));
  values.insert("chevron_glyph", QString("url(%1)").arg(GlyphPath("chevron", tokens.text_muted)));
  values.insert("chevron_up_glyph",
                QString("url(%1)").arg(GlyphPath("chevron_up", tokens.text_muted)));
  return values;
}

// Substituted by name rather than by search-and-replace: replacing "@text"
// textually would also eat the "@text_muted" occurrences, and an unknown token
// should be visible as an empty declaration rather than silently left as
// literal "@nonsense" in the stylesheet.
QString RenderQss(const Tokens& tokens) {
  QFile file(":/themes/base.qss");
  if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
  QString sheet = QString::fromUtf8(file.readAll());
  // Its text sizes follow the text size; the @font_size tokens are already scaled.
  static const QRegularExpression font_px("font-size:\\s*(\\d+)px");
  for (QRegularExpressionMatch match = font_px.match(sheet); match.hasMatch();
       match = font_px.match(sheet, match.capturedStart() + 1)) {
    sheet.replace(match.capturedStart(1), match.capturedLength(1),
                  QString::number(TextPx(match.captured(1).toInt())));
  }

  const QHash<QString, QString> values = QssValues(tokens);
  static const QRegularExpression placeholder("@([a-z_]+)");
  QString out;
  out.reserve(sheet.size());
  qsizetype last = 0;
  QRegularExpressionMatchIterator matches = placeholder.globalMatch(sheet);
  while (matches.hasNext()) {
    const QRegularExpressionMatch match = matches.next();
    out += sheet.mid(last, match.capturedStart() - last);
    out += values.value(match.captured(1));
    last = match.capturedEnd();
  }
  out += sheet.mid(last);
  return out;
}

QPalette PaletteFor(const Tokens& tokens) {
  QPalette palette;
  palette.setColor(QPalette::Window, tokens.window);
  palette.setColor(QPalette::WindowText, tokens.text);
  palette.setColor(QPalette::Base, tokens.surface);
  palette.setColor(QPalette::AlternateBase, tokens.surface_alt);
  palette.setColor(QPalette::Text, tokens.text);
  palette.setColor(QPalette::PlaceholderText, tokens.text_muted);
  palette.setColor(QPalette::Button, tokens.surface);
  palette.setColor(QPalette::ButtonText, tokens.text);
  palette.setColor(QPalette::ToolTipBase, tokens.surface_alt);
  palette.setColor(QPalette::ToolTipText, tokens.text);
  palette.setColor(QPalette::Highlight, tokens.accent);
  palette.setColor(QPalette::HighlightedText, tokens.on_accent);
  palette.setColor(QPalette::Link, tokens.accent);
  palette.setColor(QPalette::BrightText, tokens.error);
  palette.setColor(QPalette::Disabled, QPalette::Text, tokens.text_muted);
  palette.setColor(QPalette::Disabled, QPalette::ButtonText, tokens.text_muted);
  palette.setColor(QPalette::Disabled, QPalette::WindowText, tokens.text_muted);
  return palette;
}

QString DesktopTheme() {
  Qt::ColorScheme scheme = QGuiApplication::styleHints()->colorScheme();
  // Qt's theme for some desktops doesn't ask the portal.
  if (scheme == Qt::ColorScheme::Unknown && g_desktop_scheme) scheme = *g_desktop_scheme;
  return scheme == Qt::ColorScheme::Light ? "mira-light" : "mira-dark";
}

// Styles the app with the theme read last, the user's overrides and hidden mode.
void Restyle() {
  g_tokens = g_theme_tokens;

  // Last word: a theme supplies the shape, the user's own adjustment wins
  // over it.
  if (g_overrides.tile_spacing) g_tokens.tile_spacing = *g_overrides.tile_spacing;
  if (g_overrides.grid_margin) g_tokens.grid_margin = *g_overrides.grid_margin;
  if (g_overrides.radius_tile) g_tokens.radius_tile = *g_overrides.radius_tile;
  if (g_overrides.radius_panel) g_tokens.radius_panel = *g_overrides.radius_panel;
  if (g_overrides.radius_control) g_tokens.radius_control = *g_overrides.radius_control;
  if (g_hidden_mode) g_tokens.accent = g_tokens.accent_hidden;
  g_tokens.font_size_small = TextPx(g_theme_tokens.font_size_small);
  g_tokens.font_size_heading = TextPx(g_theme_tokens.font_size_heading);
  g_styled_points = TextPoints();

  UseFusion();
  KeepFont();
  QApplication::setPalette(PaletteFor(g_tokens));
  qApp->setStyleSheet(RenderQss(g_tokens));
  emit Notifier::Instance() -> Changed();
}

void ApplyResolved(const QString& resolved) {
  g_resolved = resolved;
  g_applied = true;
  g_theme_tokens = ReadTokens(resolved);
  Restyle();
}

// Follows the desktop: its colors once its theme changes, and its light or dark preference for
// "auto". Qt sends ThemeChange to every window, so one restyle covers them all.
class DesktopWatch : public QObject {
 public:
  DesktopWatch() {
    qApp->installEventFilter(this);
    connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged, this,
            &DesktopWatch::Schedule);
  }

  bool eventFilter(QObject* watched, QEvent* event) override {
    if (event->type() == QEvent::ThemeChange) Schedule();
    return QObject::eventFilter(watched, event);
  }

 private:
  void Schedule() {
    if (std::exchange(pending_, true)) return;
    QTimer::singleShot(0, this, [this] {
      pending_ = false;
      ReadSystemPalette();
      ApplyResolved(g_name == "auto" ? DesktopTheme() : g_resolved);
    });
  }

  bool pending_ = false;
};

}  // namespace

QString ColorToQss(const QColor& color) {
  if (color.alpha() == 255) return color.name(QColor::HexRgb);
  return QString("rgba(%1, %2, %3, %4)")
      .arg(color.red())
      .arg(color.green())
      .arg(color.blue())
      .arg(color.alphaF(), 0, 'f', 3);
}

void SetStyleSheet(QWidget* widget, const QString& sheet) {
  if (widget->styleSheet() != sheet) widget->setStyleSheet(sheet);
}

namespace {
// The platform theme refills Qt's per-class fonts (QLabel, QPushButton...) at the desktop's size
// when the desktop's settings arrive (the portal answers after start) or change, while fields keep
// the app's, so labels would read a point off the fields beside them. Setting the app font again
// clears those. A new desktop size, when the text follows it, restyles for the sheet's sizes.
class FontKeeper : public QObject {
 public:
  FontKeeper() {
    qApp->installEventFilter(this);
    Schedule();
  }

  // The answer can come before any window (so with no ThemeChange) and before or after the first
  // check: its palette reaches the application itself, and every window's first show checks too.
  bool eventFilter(QObject* watched, QEvent* event) override {
    switch (event->type()) {
      case QEvent::ThemeChange:
      case QEvent::ApplicationPaletteChange:
      case QEvent::ApplicationFontChange:
        Schedule();
        break;
      case QEvent::Show:
        if (auto* widget = qobject_cast<QWidget*>(watched); widget != nullptr && widget->isWindow())
          Schedule();
        break;
      default:
        break;
    }
    return QObject::eventFilter(watched, event);
  }

 private:
  void Schedule() {
    if (std::exchange(pending_, true)) return;
    QTimer::singleShot(0, this, [this] {
      pending_ = false;
      if (g_applied && TextPoints() != g_styled_points) return Restyle();  // sets the font too
      KeepFont();
    });
  }

  bool pending_ = false;
};
}  // namespace

void KeepTextSize() {
  KeepFont();
  static FontKeeper* keeper = new FontKeeper;
  Q_UNUSED(keeper);
}

const Tokens& Current() {
  return g_tokens;
}

const Tokens& ThemeDefaults() {
  return g_theme_tokens;
}

const Overrides& CurrentOverrides() {
  return g_overrides;
}

void SetOverrides(const Overrides& overrides) {
  g_overrides = overrides;
  ApplyResolved(g_resolved);
}

void SetSeeThroughPopups(bool on) {
  g_see_through_popups = on;
}

void OnPolish(std::function<void(QWidget*)> hook) {
  UseFusion();  // the style that runs the hooks
  g_polish_hooks.push_back(std::move(hook));
}

void SetStyleProperty(QWidget* widget, const char* name, const QString& value) {
  if (widget == nullptr) return;
  if (widget->property(name).toString() == value) return;
  widget->setProperty(name, value);
  // An unpolished widget reads the property when it's first polished.
  if (!widget->testAttribute(Qt::WA_WState_Polished)) return;
  widget->style()->unpolish(widget);
  widget->style()->polish(widget);
}

QString CurrentName() {
  return g_name;
}

Tokens Peek(const QString& name) {
  return ReadTokens(name == "auto" ? DesktopTheme() : name);
}

void WriteUserCopies() {
  std::error_code error;
  std::filesystem::create_directories(UserThemeDir(), error);
  for (const QString& name : {QString("mira-dark"), QString("mira-light")}) {
    if (QFile::exists(UserPath(name))) continue;
    QFile file(UserPath(name));
    if (file.open(QIODevice::WriteOnly | QIODevice::Text))
      file.write(QByteArray::fromStdString(ReadText(BundledPath(name))));
  }
}

Notifier* Notifier::Instance() {
  static Notifier instance;
  return &instance;
}

QStringList Available() {
  QStringList names{"mira-dark", "mira-light"};
  QDir dir(QString::fromStdString(UserThemeDir().string()));
  for (const QFileInfo& info : dir.entryInfoList({"*.toml"}, QDir::Files, QDir::Name)) {
    const QString name = info.completeBaseName();
    if (!names.contains(name)) names.push_back(name);
  }
  return names;
}

void Apply(const QString& name) {
  g_name = name.isEmpty() ? "auto" : name;
  static DesktopWatch* watch = new DesktopWatch;
  Q_UNUSED(watch);
  ApplyResolved(g_name == "auto" ? DesktopTheme() : g_name);
}

void SetDesktopAppearance(std::optional<QColor> accent, std::optional<Qt::ColorScheme> scheme) {
  if (accent == g_desktop_accent && scheme == g_desktop_scheme) return;
  g_desktop_accent = accent;
  g_desktop_scheme = scheme;
  if (g_applied) ApplyResolved(g_name == "auto" ? DesktopTheme() : g_resolved);
}

void SetHiddenMode(bool on) {
  if (on == g_hidden_mode) return;
  g_hidden_mode = on;
  Restyle();
}

void Configure(const QString& name, const Overrides& overrides) {
  g_overrides = overrides;
  Apply(name);
}

}  // namespace mira_gui::theme
