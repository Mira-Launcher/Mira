#pragma once

#include <QString>
#include <string>
#include <utility>
#include <vector>

// Big screen settings with a few named values, as (value, label), for big screen's own settings
// and the desktop's.
namespace mira_gui::bigscreen {

inline const std::vector<std::pair<std::string, QString>> kButtonKinds = {
    {"auto", "Match controller"}, {"xbox", "Xbox"}, {"ps", "PlayStation"}, {"nin", "Nintendo"}};
inline const std::vector<std::pair<std::string, QString>> kStick = {
    {"low", "Low"}, {"medium", "Medium"}, {"high", "High"}};
inline const std::vector<std::pair<std::string, QString>> kRepeat = {
    {"slow", "Slow"}, {"normal", "Normal"}, {"fast", "Fast"}};
inline const std::vector<std::pair<std::string, QString>> kRumble = {
    {"off", "Off"}, {"light", "Light"}, {"strong", "Strong"}};
// mirad's voice.mode and voice.local_model, as its schema labels them.
inline const std::vector<std::pair<std::string, QString>> kVoiceModes = {
    {"off", "Off"}, {"managed", "Managed by Mira"}, {"server", "Your server"}};
inline const std::vector<std::pair<std::string, QString>> kVoiceModels = {
    {"tiny", "Tiny (32 MB)"}, {"base", "Base (60 MB)"}, {"small", "Small (190 MB)"}};
inline const std::vector<std::pair<int, QString>> kIdle = {
    {0, "Never"}, {15, "15 minutes"}, {30, "30 minutes"}, {60, "1 hour"}};

}  // namespace mira_gui::bigscreen
