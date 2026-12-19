#pragma once

// 统一的校验结果类型：红色阻断 / 黄色警告 / 正常。
// 仅用于界面提示，不参与任何 FPK 二进制处理。

#include <QList>
#include <QString>

enum class CheckLevel {
    Ok,      // 正常
    Warning, // 黄色警告，不阻断打包
    Error    // 红色阻断，禁止打包
};

struct CheckItem {
    CheckLevel level = CheckLevel::Ok;
    QString text;
};

using CheckList = QList<CheckItem>;

inline CheckItem okItem(const QString& text) { return CheckItem{CheckLevel::Ok, text}; }
inline CheckItem warnItem(const QString& text) { return CheckItem{CheckLevel::Warning, text}; }
inline CheckItem errItem(const QString& text) { return CheckItem{CheckLevel::Error, text}; }

inline int countLevel(const CheckList& list, CheckLevel level)
{
    int n = 0;
    for (const CheckItem& item : list) {
        if (item.level == level) {
            ++n;
        }
    }
    return n;
}