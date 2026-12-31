#include "app/SwitchUiSkin.hpp"

#include <array>
#include <string>
#include <string_view>

namespace winter::app {

namespace {

struct TextRule {
    std::string_view match;
    std::string_view replace;
    bool exact_only = false;
};

// All 39 unique audited PC prompt strings (54 sites across Map004/010/021/026/039/077/085/090/
// 101/148 & CE0012/0098/0635/0760) + 16 untranslated Japanese UI labels (`System.terms`,
// `sai_Scenefile`, `SceneGlossary`, `FTKR_SkillTreeSystem`, `Vitsuno_PictureGallery`).
// Strictly harmonized with locked Phase 3A A1-A4 controls:
//   - Confirm/select: Ⓐ / 触屏
//   - Menu / Cancel / Redraw / Challenge / Advance: Ⓑ
//   - Skill-holder switch (mouse wheel): Ⓛ/Ⓡ
//   - H-Scene: ZR hold gauge / ZL lock / Ⓧ cum (separate from Ⓐ) / Ⓑ cancel or flip
//   - Time-Skip Pic #70: NO single-key shortcut (select via D-pad snap or touch only)
// Excludes all 4 H-scene story lines (`按住了结衣的头`, `主动按住乳房`, `我会帮你按住的`) and
// `Items[423]` literal caster-wheel shelf (`滚轮`).
constexpr std::array<TextRule, 64> kRules{{
    // ---- 1. Untranslated Japanese UI Labels (exact-match prioritized) ----
    {"日付：", "日期：", false},
    {"常時ダッシュ", "自动奔跑", true},
    {"コマンド記憶", "记忆指令", true},
    {"売却する", "出售", true},
    {"やめる", "退出", true},
    {"タイトルへ", "返回标题", true},
    {"ゲーム終了", "结束游戏", true},
    {"セーブ", "保存", true},
    {"オプション", "设置", true},
    {"ニューゲーム", "开始游戏", true},
    {"コンティニュー", "继续游戏", true},
    {"ギャラリー", "画廊", true},
    {"用語辞典", "照片图鉴", true},
    {"使う", "使用", true},
    {"スキル習得", "学习技能", true},
    {"%1 の%2を獲得！", "获得了 %1 点%2！", true},
    {"現在の経験値", "当前经验值", false},
    {"次のレベルまで", "距下一级", false},
    {"現在の%1", "当前%1", true},
    {"次の%1まで", "距下一%1", true},
    {"レベル", "等级", true},
    {"回復アイテム", "回复道具", true},
    {"アチーブメント", "成就", true},

    // ---- 2. Map021 Opening / Map010 Hub Tutorial (A3/A4 harmonized) ----
    {"※本游戏使用鼠标", "※本游戏支持手柄按键", false},
    {"　及键盘来操作。", "　及触屏操作。", false},
    {"依靠\\c[14]鼠标·点击\\c[0]来完成的。",
     "依靠\\c[14]触屏或手柄光标\\c[0]来完成。", false},
    {"\\c[14]点击想要调查的地点",
     "\\c[14]触屏或按\xEE\x83\xA0选择调查地点", false},
    {"当鼠标的光标移动到相关位置上，",
     "当光标移动到相关位置上，", false},
    {"所以当鼠标有了变化，就试着点击吧。",
     "看到光标变化时，就试着按\xEE\x83\xA0确认吧。", false},
    {"另外，点击画面右下角的\\c[14]快进至下个时间段\\c[0]，",
     "另外，选择画面右下角的\\c[14]快进至下个时间段\\c[0]，", false},
    {"就多多点击跳过吧。",
     "就多多使用跳过吧。", false},
    {"\\c[14]点击鼠标右键\\c[0]，",
     "\\c[14]按下\xEE\x83\xA1键\\c[0]，", false},
    {"将鼠标移动至角色栏位后，",
     "将光标移动至角色栏位后，", false},
    {"左键点击的话，还能直接\\c[14]移动至角色所在地点\\c[0]。",
     "按\xEE\x83\xA0或触屏选择，还能直接\\c[14]移动至角色所在地点\\c[0]。", false},
    {"\\c[14]当经验累积到100时点击\\c[0]，",
     "\\c[14]当经验累积到100时选择\\c[0]，", false},
    {"点击\\c[14]2次\\c[0]鼠标右键后，",
     "按下\\c[14]2次\\c[0]\xEE\x83\xA1键后，", false},
    {"点击\\c[14]3次\\c[0]鼠标右键，",
     "按下\\c[14]3次\\c[0]\xEE\x83\xA1键，", false},
    {"试着点击\\c[14]升级\\c[0]吧！",
     "试着选择\\c[14]升级\\c[0]吧！", false},

    // ---- 3. Map010 Inline Prompts, Menko Counter, Help Mode (`tasukete`) ----
    {"\\c[14]右键：取消\\c[0]", "\\c[14]\xEE\x83\xA1：取消\\c[0]", false},
    {"可以点\\c[14]左下箭头\\c[0]或是\\c[14]鼠标右键\\c[0]回家。",
     "可以选\\c[14]左下箭头\\c[0]或按\\c[14]\xEE\x83\xA1键\\c[0]回家。", false},
    {"落地的一瞬间按下鼠标左键\\c[0]",
     "落地的一瞬间按\xEE\x83\xA0或触屏\\c[0]", false},
    {"鼠标右键：确认内裤", "\xEE\x83\xA1：确认内裤", false},
    {"\\c[14]当鼠标操作无效\\c[0]时使用，或许能有改善……",
     "\\c[14]当操作无响应或卡住\\c[0]时使用，或许能有改善……", false},
    {"鼠标右键：确认状态", "\xEE\x83\xA1：确认状态", false},
    {"(右键：取消)", "(\xEE\x83\xA1：取消)", false},

    // ---- 4. Map004 Diary Redraw ----
    {"\\c[14]翻到最新的日记页面并点击鼠标右键\\c[0]，",
     "\\c[14]翻到最新的日记页面并按下\xEE\x83\xA1键\\c[0]，", false},
    {"◆按鼠标右键可以重新绘制",
     "◆按\xEE\x83\xA1键可以重新绘制", false},

    // ---- 5. Map026 Bath / H-Scene Tutorial (A3 locked: L/R wheel, ZR gauge, ZL lock, X cum) ----
    {"\\c[14]再点一下美雪\\c[0]试试！",
     "\\c[14]再触屏或按\xEE\x83\xA0选择美雪\\c[0]试试！", false},
    {"但通过点击右下的\\c[14]箭头图标\\c[0]，",
     "但选择右下\\c[14]切换图标\\c[0]或按\xEE\x83\xA4/\xEE\x83\xA5键，", false},
    {"这些操作通过上下滑动", "这些操作通过按下", false},
    {"\\c[14]鼠标滚轮\\c[0]", "\\c[14]\xEE\x83\xA4 / \xEE\x83\xA5 键\\c[0]", false},
    {"点击选择想要使用的技能后，", "选择想要使用的技能后，", false},
    {"使用\\c[14]带有技能图标的光标点击女主角\\c[0]，",
     "使用\\c[14]带有技能图标的光标选择女主角\\c[0]，", false},
    {"从快捷栏中选择技能并点击\\c[14]地图上的女主角\\c[0]，",
     "从快捷栏中选择技能并选中\\c[14]地图上的女主角\\c[0]，", false},
    {"在本作中，通过\\c[14]点击选择做爱中的角色\\c[0]，",
     "在本作中，通过\\c[14]触屏或按\xEE\x83\xA0选择做爱中的角色\\c[0]，", false},
    {"试着点击角色，", "试着选择角色，", false},
    {"\\c[14]点击角色\\c[0]", "\\c[14]选择角色\\c[0]", false},
    {"在画面的空白处按住\\c[14]鼠标左键\\c[0]不放，",
     "按住\\c[14]\xEE\x83\xA7键或触屏\\c[0]不放，", false},
    {"长按左键：\\c[14]体位加速\\c[0]", "长按\xEE\x83\xA7/触屏：\\c[14]体位加速\\c[0]", false},
    {"放开左键：\\c[14]体位减速\\c[0]", "放开\xEE\x83\xA7/触屏：\\c[14]体位减速\\c[0]", false},
    {"点击右键：\\c[14]锁定速度\\c[0]", "按下\xEE\x83\xA6键：\\c[14]锁定速度\\c[0]", false},
    {"可以通过\\c[14]按下鼠标中键、确认键、",
     "可以通过\\c[14]按下\xEE\x83\xA2键，或", false},
    {"维持最大加速阶段\\c[0]这几种方式做到。",
     "维持最大加速阶段\\c[0]等方式做到。", false},

    // ---- 6. Map039 Camera, Map077/085/090 Menko/NPC, Map101 PullUp, Map148 Onsen, CEs ----
    {"跟随鼠标光标", "跟随光标", false},
}};

// Additional exact/context rules kept in a second flat array so static init stays clean & compact.
constexpr std::array<TextRule, 15> kExtraRules{{
    {"点击之后，", "选择之后，", true},
    {"在拍照模式中点击想要拍摄的目标",
     "在拍照模式中按\xEE\x83\xA0/\xEE\x83\xA7或触屏拍摄目标", false},
    {"直接\\c[14]点击人物\\c[0]", "直接\\c[14]选择人物\\c[0]", false},
    {"在右键点击的菜单下方\\c[14]成就\\c[0]栏中",
     "在按\xEE\x83\xA1打开的菜单下方\\c[14]成就\\c[0]栏中", false},
    {"从菜单中点击进入后", "从菜单中选择进入后", false},
    {"＞\\c[14]\"右键\"\\c[0]点击地图上的NPC，",
     "＞对地图上的NPC按\\c[14]\xEE\x83\xA1键\\c[0]，", false},
    {"就要\\c[14]右键确认经验值\\c[0]……",
     "就要按\\c[14]\xEE\x83\xA1键确认经验值\\c[0]……", false},
    {"对可疑人士按下右键搭话，", "对可疑人士按下\xEE\x83\xA1键搭话，", false},
    {"鼠标右键：结束", "\xEE\x83\xA1键：结束", false},
    {"（右键便可以推进剧情）", "（按\xEE\x83\xA1键便可以推进剧情）", false},
    {"点击图标试试看吧", "选择图标试试看吧", false},
    {"的瞬间按下按键\\c[14]发动反攻\\c[0]",
     "的瞬间按\xEE\x83\xA0键\\c[14]发动反攻\\c[0]", false},
    {"\\c[14]鼠标移动到对方身上，", "\\c[14]光标移动到对方身上，", false},
    {"点击右键！", "按下\xEE\x83\xA1键！", false},
    {"（点击标题画面右上角的图标即可显示）",
     "（选择标题画面右上角的图标即可显示）", false},
}};

void apply_rule_table(std::string& text, const TextRule* rules, std::size_t count) {
    for (std::size_t i = 0u; i < count; ++i) {
        const TextRule& r = rules[i];
        if (r.exact_only) {
            if (text == r.match) {
                text.assign(r.replace);
                return;
            }
            continue;
        }
        std::size_t pos = text.find(r.match);
        while (pos != std::string::npos) {
            text.replace(pos, r.match.size(), r.replace);
            pos = text.find(r.match, pos + r.replace.size());
        }
    }
}

} // namespace

std::string SwitchUiSkin::transform_text(std::string_view raw_text) {
    if (raw_text.empty()) return {};
    std::string out(raw_text);
    apply_rule_table(out, kRules.data(), kRules.size());
    apply_rule_table(out, kExtraRules.data(), kExtraRules.size());
    return out;
}

std::size_t SwitchUiSkin::rule_count() noexcept {
    return kRules.size() + kExtraRules.size();
}

} // namespace winter::app
