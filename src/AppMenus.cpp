#include "AppInternal.h"
#include "GenieEffect.h"

#include <imm.h>
#include <msctf.h>

namespace ld
{

const wchar_t* App::UiText(const wchar_t* chinese) const
{
    if (!chinese || !config_.settings.englishLanguage)
    {
        return chinese;
    }

    struct Translation { const wchar_t* zh; const wchar_t* en; };
    static constexpr Translation translations[] =
    {
        {L"打开", L"Open"},
        {L"打开新窗口", L"Open new window"},
        {L"开始", L"Start"},
        {L"搜索", L"Search"},
        {L"固定到 Dock", L"Pin to Dock"},
        {L"图标配置…", L"Icon settings..."},
        {L"图标配置 — ", L"Icon settings — "},
        {L"从 Dock 移除", L"Remove from Dock"},
        {L"退出应用", L"Quit app"},
        {L"添加应用", L"Add application"},
        {L"没有可添加的运行应用", L"No running apps to add"},
        {L"添加正在运行的应用", L"Add running applications"},
        {L"内置应用", L"Built-in apps"},
        {L"新建集合", L"New collection"},
        {L"开始菜单", L"Start Menu"},
        {L"启用隐藏", L"Turn Hiding On"},
        {L"关闭隐藏", L"Turn Hiding Off"},
        {L"启用放大", L"Turn Magnification On"},
        {L"关闭放大", L"Turn Magnification Off"},
        {L"置于屏幕上的位置", L"Position on Screen"},
        {L"左侧", L"Left"},
        {L"底部", L"Bottom"},
        {L"右侧", L"Right"},
        {L"顶部", L"Top"},
        {L"最小化时使用", L"Minimize windows using"},
        {L"神奇效果", L"Genie Effect"},
        {L"缩放效果", L"Scale Effect"},
        {L"Dock设置…", L"Dock Settings..."},
        {L"退出Dock", L"Quit Dock"},
        {L"退出 Dock", L"Quit Dock"},
        {L"确定要退出 LightDock 吗？退出后将恢复系统任务栏。", L"Are you sure you want to quit LightDock? The Windows taskbar will be restored."},
        {L"计算机管理", L"Computer Management"},
        {L"终端", L"Terminal"},
        {L"终端（管理员）", L"Terminal (Admin)"},
        {L"任务管理器", L"Task Manager"},
        {L"运行", L"Run"},
        {L"桌面", L"Desktop"},
        {L"数字时钟", L"Digital clock"},
        {L"回收站", L"Recycle Bin"},
        {L"打开回收站", L"Open Recycle Bin"},
        {L"清空回收站", L"Empty Recycle Bin"},
        {L"存储清理…", L"Storage cleanup..."},
        {L"回收站属性…", L"Recycle Bin properties..."},
        {L"控制中心", L"Control Center"},
        {L"系统设置", L"System Settings"},
        {L"打开控制中心", L"Open Control Center"},
        {L"关闭控制中心", L"Close Control Center"},
        {L"快捷设置（网络/音量/蓝牙）", L"Quick settings (Network/Volume/Bluetooth)"},
        {L"通知中心", L"Notification Center"},
        {L"系统托盘设置…", L"System tray settings..."},
        {L"右下角呼出托盘", L"Bottom-right corner tray peek"},
        {L"阻止底部任务栏时，鼠标移至屏幕右下角自动临时显示托盘", L"When hiding the taskbar, move pointer to the bottom-right corner to peek the tray"},
        {L"Dock 设置…", L"Dock settings..."},
        {L"退出", L"Quit"},
        {L"开机启动", L"Launch at startup"},
        {L"登录 Windows 时自动启动 LightDock", L"Start LightDock automatically when signing in to Windows"},
        {L"Win 图标点击", L"Win button click"},
        {L"点击行为", L"Click behavior"},
        {L"Dock 开始菜单", L"Dock Start menu"},
        {L"系统开始菜单", L"Windows Start menu"},
        {L"显示器", L"Display"},
        {L"Chinese", L"Chinese"},
        {L"English", L"English"},
        {L"行为", L"Behavior"},
        {L"背景栏", L"Dock background"},
        {L"图标", L"Icons"},
        {L"气泡", L"Tooltips"},
        {L"关于", L"About"},
        {L"背景栏模式", L"Panel mode"},
        {L"固定宽度（进入时展开）", L"Fixed width (expand on hover)"},
        {L"弹性跟随图标", L"Elastic (follows icons)"},
        {L"无动画（名称气泡正常）", L"No animation (tooltips enabled)"},
        {L"停靠位置", L"Dock position"},
        {L"底部", L"Bottom"},
        {L"顶部", L"Top"},
        {L"左侧（竖排）", L"Left (vertical)"},
        {L"右侧（竖排）", L"Right (vertical)"},
        {L"图标大小", L"Icon size"},

        {L"放大倍率", L"Magnification"},
        {L"自动隐藏/覆盖模式（不占用桌面下方空间）", L"Auto-hide/overlay (does not reserve screen space)"},
        {L"自动隐藏/覆盖模式", L"Auto-hide/overlay mode"},
        {L"收回延迟", L"Hide delay"},
        {L"自动隐藏动画时长", L"Auto-hide animation duration"},
        {L"消息提醒", L"Message alerts"},
        {L"有新消息时图标弹跳 2 下并显示未读红点", L"Bounce icon twice and show unread dot on new messages"},
        {L"阻止底部任务栏浮现", L"Block bottom taskbar"},
        {L"隐藏当前屏幕底部的 Windows 任务栏，退出后自动恢复", L"Hide the bottom Windows taskbar on this display; restores on exit"},
        {L"整体大小", L"Overall size"},
        {L"背景栏外观", L"Dock background appearance"},
        {L"自定义背景渐变", L"Custom background gradient"},
        {L"毛玻璃", L"Frosted glass"},
        {L"背景栏不透明度", L"Background opacity"},
        {L"背景栏圆角", L"Background corner radius"},
        {L"顶部颜色", L"Top color"},
        {L"底部颜色", L"Bottom color"},
        {L"全局图标设置", L"Global icon settings"},
        {L"圆角半径", L"Corner radius"},
        {L"图标在底板内的比例", L"Icon scale inside plate"},
        {L"不透明度", L"Opacity"},
        {L"内描边粗细", L"Inner stroke width"},
        {L"描边不透明度", L"Stroke opacity"},
        {L"名称气泡", L"Name tooltip"},
        {L"气泡不透明度", L"Tooltip opacity"},
        {L"淡入淡出时长", L"Fade duration"},
        {L"气泡比例", L"Tooltip scale"},
        {L"气泡圆角", L"Tooltip corner radius"},
        {L"运行应用预览沿用这些设置", L"Running-app previews use these settings"},
        {L"保存", L"Save"},
        {L"取消", L"Cancel"},
        {L"固定宽度（进入时展开）", L"Fixed width (expand on hover)"},
        {L"弹性跟随图标", L"Elastic (follows icons)"},
        {L"无动画（名称气泡正常）", L"No animation (tooltips enabled)"},
        {L"底部", L"Bottom"},
        {L"顶部", L"Top"},
        {L"左侧（竖排）", L"Left (vertical)"},
        {L"右侧（竖排）", L"Right (vertical)"},
        {L"名称", L"Name"},
        {L"程序", L"Application"},
        {L"附加命令", L"Arguments"},
        {L"图标文件", L"Icon file"},
        {L"打开所在文件夹", L"Open file location"},
        {L"浏览…", L"Browse..."},
        {L"来自所选程序", L"From selected application"},
        {L"选择程序", L"Select application"},
        {L"选择图标", L"Select icon"},
        {L"作者：TerryXu 和 ChatGPT", L"Authors: TerryXu and ChatGPT"},
        {L"联系邮箱：851858419@.com", L"Contact: 851858419@.com"},
        {L"简介：LightDock 是一款轻量、可自定义的 Windows 桌面停靠栏，让常用应用触手可及。\n支持将停靠栏放置在屏幕的上、下、左、右侧，并可设置自动隐藏、展开动画和图标悬停效果。\n你还可以调整图标大小、间距、背景渐变、圆角和透明度，打造适合自己的桌面风格。", L"About: LightDock is a lightweight, customizable Windows desktop dock that keeps your favorite apps within easy reach.\nPlace it along any screen edge and tailor its auto-hide behavior, reveal animation, and icon hover effects.\nAdjust icon size and spacing, background gradients, corner radius, and opacity to make your desktop your own."},
        {L"语言", L"Language"},
        {L"Dock 设置", L"Dock settings"},
        {L"行为", L"Behavior"},
        {L"背景栏", L"Dock background"},
        {L"图标", L"Icons"},
        {L"气泡", L"Tooltips"},
        {L"无法启动该 Windows 打包应用。请确认应用仍已安装；若此程序来自旧版本，可先运行应用，再从 Dock 重新固定。",
         L"Could not activate this packaged Windows app. Check that it is still installed. Open it from Start, then pin it to the Dock again if needed."},
        {L"快捷方式", L"Shortcut"},
        {L"图标外观", L"Icon appearance"},
        {L"自动隐藏/覆盖", L"Auto-hide/overlay"},
        {L"自定义背景渐变", L"Custom background gradient"},
        {L"启用圆角底板", L"Enable rounded icon plate"},
        {L"自定义底板透明度", L"Custom plate opacity"},
        {L"底板透明度", L"Plate opacity"},
        {L"自定义第二颜色（渐变）", L"Custom second color (gradient)"},
        {L"自定义描边颜色", L"Custom stroke color"},
        {L"自定义描边透明度", L"Custom stroke opacity"},
        {L"浏览...", L"Browse..."},
        {L"恢复默认值", L"Restore defaults"},
        {L"自动隐藏/覆盖模式（不占用停靠边空间）", L"Auto-hide/overlay (does not reserve dock-edge space)"},
        {L"添加应用…", L"Add Application..."},
        {L"  · 主显示器", L"  · Primary"},
        {L"通用", L"General"},
        {L"自动隐藏", L"Auto-hide"},
        {L"不占用停靠边的屏幕空间", L"Doesn't reserve space along the docked edge"},
        {L"动画时长", L"Animation duration"},
        {L"外观", L"Appearance"},
        {L"圆角", L"Corner radius"},
        {L"颜色", L"Color"},
        {L"关闭渐变时，背景栏使用单一颜色。", L"With the gradient off, the dock background uses a single color."},
        {L"背景颜色", L"Background color"},
        {L"渐变", L"Gradient"},
        {L"渐变底部颜色", L"Gradient bottom color"},
        {L"渐变关闭", L"Gradient off"},
        {L"底板", L"Icon plate"},
        {L"这些是全部图标的默认值；可在图标右键菜单的“图标配置…”中单独调整。", L"Defaults for every icon. Fine-tune a single icon with \u201CIcon settings...\u201D in its context menu."},
        {L"图标比例", L"Icon scale"},
        {L"内描边", L"Inner stroke"},
        {L"粗细", L"Width"},
        {L"比例", L"Scale"},
        {L"作者", L"Authors"},
        {L"联系邮箱", L"Contact"},
        {L"轻量、可自定义的 Windows 桌面停靠栏", L"A lightweight, customizable dock for Windows"},
        {L"LightDock 让常用应用触手可及。停靠栏可以放在屏幕的上、下、左、右侧，"
         L"支持自动隐藏、展开动画和图标悬停放大；图标大小、间距、背景渐变、"
         L"圆角和透明度都可以按你的喜好调整。",
         L"LightDock keeps your favorite apps within easy reach. Place it along any screen edge, with auto-hide, reveal animation and hover magnification. Icon size, spacing, background gradient, corner radius and opacity can all be tuned to taste."},
        {L"应用", L"Application"},
        {L"自定义透明度", L"Custom opacity"},
        {L"透明度", L"Opacity"},
        {L"描边颜色", L"Stroke color"},
        {L"（自动）", L" (auto)"},
        {L"（默认）", L" (default)"},
        {L"无法打开应用", L"Couldn't open the app"},
        {L"移出 Dock", L"Remove from Dock"},
        {L"移除", L"Remove"},
        {L"好", L"OK"},
        {L"搜索引擎", L"Search engine"},
        {L"聚焦搜索设置…", L"Spotlight settings…"},
        {L"搜索结果", L"Search results"},
        {L"聚焦搜索", L"Spotlight"},
        {L"网页搜索", L"Web search"},
        {L"百度", L"Baidu"},
        {L"联网建议", L"Online suggestions"},
        {L"复制完整路径", L"Copy full path"},
        {L"开启联网建议后，输入停顿时会将关键词发送给所选引擎。关闭后仅在打开网页搜索时发送。",
         L"Online suggestions send your query to the selected engine after you pause typing. Otherwise, it is sent only when you open a web search."},
        {L"本机结果", L"Local results"},
        {L"搜索隐私", L"Search privacy"},
        {L"排除位置", L"Excluded locations"},
        {L"文件夹或磁盘", L"Folder or drive"},
        {L"添加…", L"Add…"},
        {L"选择文件夹或磁盘", L"Choose a folder or drive"},
        {L"拖入文件夹或磁盘", L"Drop folders or drives here"},
        {L"整个磁盘", L"Entire drive"},
        {L"拖入文件夹或磁盘即可排除整个目录。保存后在后台更新索引，移除条目可恢复搜索。",
         L"Drop folders or drives to exclude them and their contents. Save to update the index. Remove an entry to search it again."},
        {L"隐藏项目、系统属性项目及其他用户目录始终跳过。排除位置仅影响本机文件搜索。",
         L"Hidden items, system items and other user profiles are always skipped. Exclusions only apply to local file search."},
        {L"搜索应用", L"Search apps"},
        {L"搜索应用、文件和文件夹", L"Search apps, files and folders"},
        {L"正在搜索…", L"Searching…"},
        {L"正在建立文件索引，结果会自动更新", L"Indexing files. Results will update automatically."},
        {L"没有找到匹配项", L"No matches found"},
        {L"文件", L"File"},
        {L"PDF 文稿", L"PDF Documents"},
        {L"文稿", L"Documents"},
        {L"图像", L"Images"},
        {L"影音", L"Media"},
        {L"压缩包", L"Archives"},
        {L"其他文件", L"Other Files"},
        {L"所有应用", L"All apps"},
        {L"没有找到应用", L"No matching apps"},
        {L"打开系统开始菜单", L"Windows Start menu"},
        {L"以管理员身份运行", L"Run as administrator"},
        {L"锁定", L"Lock"},
        {L"注销", L"Sign out"},
        {L"重启", L"Restart"},
        {L"关机", L"Shut down"},
        {L"置顶", L"Pinned"},
        {L"取消置顶", L"Unpin"},
        {L"把应用拖到这里，或点击图标右上角的图钉来置顶", L"Drag apps here, or click the pin on an app's icon"},
        {L"未分组", L"Ungrouped"},
        {L"已隐藏", L"Hidden"},
        {L"隐藏", L"Hide"},
        {L"取消隐藏", L"Unhide"},
        {L"设置", L"Settings"},
        {L"电源", L"Power"},
        {L"内置 Dock 应用", L"Built-in Dock app"},
        {L"时钟显示", L"Clock display"},
        {L"显示样式", L"Display style"},
        {L"数字显示", L"Digital"},
        {L"双格数字", L"Wide digital"},
        {L"数字时钟配色", L"Digital clock colors"},
        {L"底色", L"Background color"},
        {L"底部光晕", L"Bottom glow"},
        {L"外边框", L"Outer border"},
        {L"分隔线", L"Divider"},
        {L"小时数字", L"Hour digits"},
        {L"分钟数字", L"Minute digits"},
        {L"表盘底板", L"Clock face plate"},
        {L"配色模式", L"Color mode"},
        {L"自动变色", L"Auto by time"},
        {L"固定配色", L"Fixed palette"},
        {L"透明度", L"Opacity"},
        {L"底板透明度", L"Plate opacity"},
        {L"边框透明度", L"Border opacity"},
        {L"时段配色", L"Time-of-day palettes"},
        {L"展开", L"Expand"},
        {L"收起", L"Collapse"},
        {L"早晨", L"Morning"},
        {L"上午", L"Forenoon"},
        {L"中午", L"Noon"},
        {L"下午", L"Afternoon"},
        {L"傍晚", L"Evening"},
        {L"午夜", L"Midnight"},
        {L"时间节点", L"Time anchor"},
        {L"顶部颜色 (0%)", L"Top color (0%)"},
        {L"启用中间色 (50%)", L"Use middle stop (50%)"},
        {L"中间色 (50%)", L"Middle color (50%)"},
        {L"底部颜色 (100%)", L"Bottom color (100%)"},
        {L"文字颜色", L"Text color"},
        {L"边框颜色", L"Border color"},
        {L"表盘配色", L"Analog dial palette"},
        {L"刻度与指针颜色", L"Ticks & hands color"},
        {L"秒针颜色", L"Second hand color"},
        {L"表盘显示", L"Analog watch face"},
        {L"数字粗细", L"Digit weight"},
        {L"细", L"Light"},
        {L"标准", L"Regular"},
        {L"粗", L"Bold"},
        {L"使用默认图标", L"Default built-in icon"},
        {L"合集", L"Collection"},
        {L"合集设置", L"Collection settings"},
        {L"边框", L"Border"},
        {L"缺省方块", L"Thumbnail backing"},
        {L"缩略图底板", L"Thumbnail backing"},
        {L"菜单", L"Menu"},
        {L"自定义菜单背景色", L"Custom menu background"},
        {L"菜单背景色", L"Menu background"},
        {L"跟随图标底板", L"Use icon background"},
        {L"添加合集", L"Add collection"},
        {L"新建自定义合集", L"New custom collection"},
        {L"下载", L"Downloads"},
        {L"最近下载", L"Recent downloads"},
        {L"堆叠纸张底衬", L"Stack paper backdrop"},
        {L"文件堆栈模式下在图标后显示折角纸张底衬", L"Show folded paper sheets behind icons in stack mode"},
        {L"下载图标", L"Downloads icon"},
        {L"系统图标", L"System icon"},
        {L"最新文件", L"Latest file"},
        {L"文件堆栈", L"File stack"},
        {L"添加下载文件夹…", L"Add download folder…"},
        {L"移除下载来源", L"Remove download source"},
        {L"添加文件夹合集…", L"Add folder collection..."},
        {L"新建合集", L"New Collection"},
        {L"打开菜单", L"Open menu"},
        {L"在资源管理器中打开", L"Open in Explorer"},
        {L"刷新预览", L"Refresh preview"},
        {L"添加文件…", L"Add files..."},
        {L"添加文件夹…", L"Add folder..."},
        {L"移除条目", L"Remove entry"},
        {L"文件夹为空", L"Folder is empty"},
        {L"合集为空（可拖入文件或图标）", L"Collection is empty (drag files or Dock icons here)"},
        {L"更多项目", L"More items"},
        {L"查看更多", L"View more"},
        {L"选择文件夹", L"Select folder"},
        {L"添加到合集", L"Add to collection"},
        {L"文件夹", L"Folder"},
        {L"类型", L"Type"},
        {L"自定义合集（支持拖入不同来源项目）", L"Custom collection (accepts dragged files or apps)"},
        {L"已收录条目", L"Items"},
        {L" 项", L" items"},
        {L"添加合集…", L"Add collection..."},
        {L"编辑合集…", L"Edit collection..."},
        {L"文件夹合集（未选择目录）", L"Folder collection (no directory chosen)"},
        {L"自定义合集 · ", L"Custom collection · "},
        {L"合集类型", L"Collection type"},
        {L"自定义合集（多来源汇总）", L"Custom collection (items from anywhere)"},
        {L"文件夹合集（自动同步目录）", L"Folder collection (mirrors folder)"},
        {L"绑定文件夹", L"Linked folder"},
        {L"添加条目", L"Add items"},
        {L"提示：也可以直接把文件、快捷方式或文件夹拖入此窗口", L"Tip: You can also drag files, shortcuts, or folders into this window"},
        {L"从文件添加", L"Add from files"},
        {L"从文件夹添加", L"Add from folder"},
        {L"合集内容", L"Collection items"},
        {L"暂无条目：点击上方按钮或直接把文件拖入此窗口", L"No items yet: click a button above or drag files here"},
        {L"清空列表", L"Clear list"},
        {L"创建合集", L"Create collection"},
        {L"请选择有效文件夹", L"Select a valid folder"},
        {L"文件夹合集需要指定一个存在的本地目录。", L"A folder collection requires an existing local directory."},
        {L"自定义合集（多来源手动添加）", L"Custom collection (add items manually)"},
        {L"监控文件夹（自动同步目录变化）", L"Monitored folder (auto-sync directory)"},
        {L"监控文件夹", L"Monitored folder"},
        {L"自定义合集支持修改每项的名称与图标；如需自动同步整个目录，请在上方选择“监控文件夹”", L"Edit each item's name and icon below, or switch type above to monitor an entire folder"},
        {L"添加文件", L"Add files"},
        {L"暂无目录：可选择或拖入文件夹到这里", L"No folder linked: browse or drop a folder here"},
        {L"暂无条目：可拖入文件到这里", L"No items yet: drag and drop files here"},
        {L"此模式自动监控整个文件夹内容并实时同步，不是批量导入", L"Automatically mirrors the folder contents in real time (not a batch import)"},
        {L"支持程序、快捷方式、网址或文件，或点击上方「添加文件…」", L"Drop apps, shortcuts, URLs, or files, or click \"Add files...\" above"},
        {L"拖入其他文件夹可切换监控目录", L"Drop another folder here to switch directory"},
        {L"可继续拖入文件到这里添加", L"Drop more files here to add"},
        {L"编辑", L"Edit"},
        {L"编辑条目", L"Edit item"},
        {L"编辑合集条目", L"Edit collection item"},
        {L"当前图标", L"Current icon"},
        {L"默认图标", L"Default icon"},
        {L"条目设置", L"Item settings"},
        {L"图标", L"Icon"},
        {L"恢复默认图标", L"Reset icon"},
        {L"确定", L"OK"},
        {L"图标库", L"Icon Library"},
        {L"自定义图标", L"Custom icons"},
        {L"内置 Emoji 图标", L"Built-in Emoji icons"},
        {L"添加图片 / ICO", L"Add image / ICO"},
        {L"图标库目录", L"Library folder"},
        {L"打开文件夹", L"Open folder"},
        {L"暂无自定义图标", L"No custom icons yet"},
        {L"点击上方「添加文件…」或直接将图片、ICO 拖入此处", L"Click \"Add files...\" above or drop image / ICO files here"},
        {L"点击上方「添加文件…」、直接拖入图片/ICO，或按 Ctrl+V 粘贴", L"Click \"Add files...\", drop image/ICO files here, or press Ctrl+V to paste"},
        {L"从剪贴板粘贴", L"Paste"},
        {L"剪贴板图片", L"Clipboard image"},
        {L"拖放图片或 ICO 到此处更换图标", L"Drop an image or ICO here to change icon"},
        {L"也支持按 Ctrl+V 或点击此处粘贴剪贴板图片", L"Or press Ctrl+V / click here to paste from clipboard"},
        {L"移出合集", L"Remove from Collection"},
        {L"未读数字角标", L"Unread count badges"},
        {L"显示即时通讯软件及系统通知未读数（忽略浏览器网页未读）", L"Show unread counts from IM apps and Windows notifications (ignores browser tabs)"},
        {L"多窗口指示点", L"Multi-window indicator dots"},
        {L"同一应用打开多个窗口时在图标下方显示多个圆点", L"Show multiple dots under icons with multiple open windows"},
        {L"液态玻璃边缘高光", L"Liquid Glass rim highlight"},
        {L"为 Dock 面板叠加方向性高光与内发光折射边缘", L"Add directional specular highlight and inner glass rim to the Dock panel"},
        {L"输入法", L"Input method"},
        {L"输入法切换", L"Input method switcher"},
        {L"切换输入法…", L"Switch input method..."},
        {L"美式键盘", L"US Keyboard"},
        {L"切换为英文模式", L"Switch to English mode"},
        {L"切换为中文模式", L"Switch to Chinese mode"},
        {L"语言和输入法设置…", L"Language & input settings..."},
        {L"停靠模式", L"Dock mode"},
        {L"固定停靠", L"Fixed dock"},
        {L"自动隐藏", L"Auto-hide"},
        {L"悬浮滑动", L"Floating slide"},
        {L"沿边缘位置", L"Edge position"},
        {L"离边缘距离", L"Edge offset"},
        {L"固定停靠占用桌面空间；自动隐藏移开收起；悬浮滑动不占桌面空间且可手动滑动位置", L"Fixed reserves desktop space; Auto-hide collapses when idle; Floating slide overlays the desktop at a custom position"},
        {L"全屏应用上方呼出 Dock", L"Show Dock over full-screen apps"},
        {L"全屏播放或游戏时，鼠标在屏幕边缘短暂停留可临时呼出 Dock", L"Briefly rest the pointer at the screen edge to reveal the Dock over full-screen apps"},
        {L"全屏排除应用", L"Full-screen exclusions"},
        {L"逗号分隔进程名（如 DingTalk.exe）；开启自动隐藏时这些应用全屏仍保持底部横条前置", L"Comma-separated process names (e.g. DingTalk.exe). Keeps the bottom bar on top when these apps go full-screen"},
        {L"默认", L"Default"},
        {L"请按下新的组合键（如 Win+F、Alt+Space、Ctrl+K）", L"Press a new shortcut (e.g. Win+F, Alt+Space, Ctrl+K)"},
        {L"窗口最小化神奇效果", L"Genie minimize animation"},
        {L"最小化窗口时播放吸入对应 Dock 图标的 Genie 动画", L"Play a curved Genie funnel animation into the Dock icon when minimizing"},
        {L"搜索快捷键", L"Search shortcut"},
        {L"修改…", L"Change..."},
        {L"清除", L"Clear"},
        {L"未设置", L"Not set"},
        {L"设置搜索快捷键", L"Set search shortcut"},
        {L"请按下新的组合键（如 Win+Space、Alt+Space、Ctrl+K）", L"Press a new shortcut (e.g. Win+Space, Alt+Space, Ctrl+K)"},
        {L"暂无 Emoji 图标", L"No Emoji icons"},
        {L"打开图标库", L"Open library"},
        {L"支持 PNG、ICO、JPG、BMP、WebP，可直接拖入添加；悬停图标右上角可删除。", L"Supports PNG, ICO, JPG, BMP, WebP. Drop to add; hover top-right to remove."},
        {L"支持 PNG、ICO、JPG、BMP、WebP，可直接拖入或按 Ctrl+V 粘贴添加；悬停图标右上角可删除。", L"Supports PNG, ICO, JPG, BMP, WebP. Drop or press Ctrl+V to add; hover top-right to remove."},
        {L"在任意应用、内置图标或合集条目的图标设置中，均可从图标库直接选用。", L"Available when picking an icon for any app, built-in item, or collection entry."},
        {L"内置图标库", L"Icon library"},
        {L"选择图标…", L"Choose icon..."},
        {L"更改图标", L"Change icon"},
        {L"从图标库选择", L"Choose from Icon Library"},
        {L"Emoji 图标", L"Emoji"},
        {L"点击选择 Emoji（双击立即应用）", L"Click an Emoji to select (double-click to apply)"},
        {L"搜集的图片与 ICO", L"Collected images & ICO files"},
        {L"使用所选图标", L"Use Selected"},
        {L"文件浏览器", L"File Explorer"},
        {L"悬停放大", L"Hover zoom"},
        {L"经典放大", L"Classic zoom"},
        {L"弹性跟随", L"Elastic follow"},
        {L"关闭", L"Off"},
        {L"行为与系统", L"Behavior & System"},
        {L"自动隐藏 Dock", L"Auto-hide Dock"},
        {L"移开鼠标时收起，不占屏幕空间", L"Hide when pointer leaves without reserving screen space"},
        {L"自动隐藏细节", L"Auto-hide details"},
        {L"提示条颜色", L"Indicator bar color"},
        {L"提示条不透明度", L"Indicator bar opacity"},
        {L"有新消息时图标弹跳并显示未读红点", L"Bounce icon and show unread dot on new messages"},
        {L"隐藏系统任务栏", L"Hide Windows taskbar"},
        {L"鼠标移至屏幕右下角自动临时显示托盘", L"Show system tray when moving to bottom-right corner"},
        {L"显示与语言", L"Display & Language"},
        {L"所在显示器", L"Display"},
        {L"界面语言", L"Language"},
        {L"（主显示器）", L" (Primary)"},
        {L"停靠栏背景", L"Dock background"},
        {L"启用渐变", L"Use gradient"},
        {L"图标背景", L"Icon background"},
        {L"未单独自定义的图标默认使用此样式；可在图标右键“图标配置…”中覆盖。", L"Default style for icons without a custom override; customize per icon via right-click."},
        {L"图标缩放", L"Icon scale"},
        {L"自定义第二颜色", L"Custom second color"},
        {L"细节调整", L"Fine-tuning"},
        {L"高光边框", L"Highlight border"},
        {L"图标轮廓", L"Icon outline"},
        {L"轮廓粗细", L"Outline width"},
        {L"轮廓颜色", L"Outline color"},
        {L"轮廓不透明度", L"Outline opacity"},
        {L"图形颜色", L"Glyph color"},
        {L"空回收站图标", L"Empty trash icon"},
        {L"满回收站图标", L"Full trash icon"},
        {L"边框粗细", L"Border width"},
        {L"边框不透明度", L"Border opacity"},
        {L"悬停标签", L"Hover label"},
        {L"标签大小", L"Label size"},
        {L"背景透明度", L"Background opacity"},
        {L"分隔线透明度", L"Divider opacity"},
        {L"显示秒针", L"Show second hand"},
        {L"双格显示", L"Wide two-slot layout"},
        {L"时钟背景", L"Clock background"},
        {L"显示图标背景", L"Show icon background"},
        {L"单独自定义样式", L"Customize this icon"},
        {L"关闭时使用“Dock 设置 → 外观”中的默认图标背景", L"Uses the default icon background in Dock Settings → Appearance when off"},
        {L"图标库：", L"Library: "},
        {L"添加图标到图标库", L"Add icons to library"},
    };

    for (const Translation& entry : translations)
    {
        if (wcscmp(chinese, entry.zh) == 0)
        {
            return entry.en;
        }
    }
    return chinese;
}

UINT App::RunMenu(const std::vector<ui::MenuItem>& items, POINT anchor,
                  ui::MenuOptions options)
{
    // Keep the dock's frame clock running while the menu owns the message
    // loop, so hover/launch animations finish smoothly underneath it.
    auto lastFrame = std::chrono::steady_clock::now();
    options.idle = [this, &lastFrame]()
    {
        const auto now = std::chrono::steady_clock::now();
        const double dt = std::min(
            std::chrono::duration<double>(now - lastFrame).count(), 0.05);
        lastFrame = now;
        if (animating_ || needsRender_)
        {
            needsRender_ = false;
            Tick(dt);
        }
    };

    SetForegroundWindow(window_.Handle());
    return ui::TrackMenu(window_.Handle(), items, anchor, options);
}

void App::ShowContextMenu(int index, float x, float y)
{
    using ui::MenuItem;
    std::vector<MenuItem> menu;
    menuRunningCandidates_.clear();
    menuRecentFolders_.clear();

    if (index >= 0)
    {
        const DockItem& item = *items_[static_cast<size_t>(index)];

        if (item.kind == DockItemKind::Pinned)
        {
            menu.push_back(MenuItem::Command(
                kMenuOpen, UiText(item.running ? L"打开新窗口" : L"打开")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuOpenFolder,
                                             UiText(L"打开所在文件夹")));
            menu.push_back(MenuItem::Command(kMenuEdit, UiText(L"图标配置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuRemove,
                                             UiText(L"从 Dock 移除")));
            if (item.running)
            {
                menu.push_back(MenuItem::Separator());
                menu.push_back(MenuItem::Command(kMenuQuitApp,
                                                 UiText(L"退出应用")));
            }
        }
        else if (item.kind == DockItemKind::RunningTransient)
        {
            menu.push_back(MenuItem::Command(kMenuOpen, UiText(L"打开新窗口")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuOpenFolder,
                                             UiText(L"打开所在文件夹")));
            menu.push_back(MenuItem::Command(kMenuPinRunning,
                                             UiText(L"固定到 Dock")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuQuitApp,
                                             UiText(L"退出应用")));
        }
        else if (item.kind == DockItemKind::Collection)
        {
            menu.push_back(MenuItem::Command(
                kMenuOpen, UiText(L"打开菜单")));
            if (item.collectionIsFolder)
            {
                menu.push_back(MenuItem::Command(
                    kMenuCollectionOpenFolder, UiText(L"在资源管理器中打开")));
                menu.push_back(MenuItem::Command(
                    kMenuCollectionRefresh, UiText(L"刷新预览")));
            }
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(
                kMenuEditCollection, UiText(L"编辑合集…")));
            menu.push_back(MenuItem::Command(kMenuEdit, UiText(L"图标配置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(
                kMenuRemove, UiText(L"从 Dock 移除")));
        }
        else if (item.IsDownloads())
        {
            menu.push_back(MenuItem::Command(kMenuDownloadsSettings, UiText(L"下载图标设置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuRemove, UiText(L"从 Dock 移除")));
        }
        else if (item.kind == DockItemKind::TrashWidget)
        {
            menu.push_back(MenuItem::Command(
                kMenuEmptyTrash, UiText(L"清空回收站"),
                trashItemCount_ > 0));
            menu.push_back(MenuItem::Command(
                kMenuTrashProperties, UiText(L"回收站属性…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuEdit, UiText(L"图标配置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(
                kMenuRemove, UiText(L"从 Dock 移除")));
        }
        else if (item.kind == DockItemKind::FileExplorer)
        {
            menuRecentFolders_ = EnumerateRecentFolders(recentExplorerFolders_, 5);
            ComPtr<IWICBitmap> fallbackFolderIcon;
            for (size_t i = 0; i < menuRecentFolders_.size(); ++i)
            {
                const std::wstring& folderPath = menuRecentFolders_[i];
                const bool isUnc = folderPath.size() >= 2
                    && folderPath[0] == L'\\' && folderPath[1] == L'\\';
                std::wstring label;
                ComPtr<IWICBitmap> folderIcon;
                if (!isUnc)
                {
                    AppInfo info = icons_.Inspect(folderPath, 32);
                    label = !info.name.empty() ? info.name : GetShellDisplayName(folderPath);
                    folderIcon = info.icon;
                }
                if (label.empty())
                {
                    label = GetFileName(folderPath);
                }
                if (label.empty())
                {
                    label = folderPath;
                }
                if (!folderIcon)
                {
                    if (!fallbackFolderIcon)
                    {
                        fallbackFolderIcon = icons_.Inspect(WindowsExplorerPath(), 32).icon;
                    }
                    folderIcon = fallbackFolderIcon;
                }

                MenuItem entry = MenuItem::Command(
                    kMenuRecentFolderBase + static_cast<UINT>(i), label);
                entry.icon = AsBitmapSource(folderIcon.Get());
                menu.push_back(std::move(entry));
            }
            if (!menuRecentFolders_.empty())
            {
                menu.push_back(MenuItem::Separator());
            }
            menu.push_back(MenuItem::Command(
                kMenuOpen, UiText(item.running ? L"打开新窗口" : L"打开")));
            menu.push_back(MenuItem::Command(kMenuEdit, UiText(L"图标配置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuRemove,
                                             UiText(L"从 Dock 移除")));
            if (item.running)
            {
                menu.push_back(MenuItem::Separator());
                menu.push_back(MenuItem::Command(kMenuQuitApp,
                                                 UiText(L"退出应用")));
            }
        }
        else if (item.kind == DockItemKind::ImeSwitcher)
        {
            menu.push_back(MenuItem::Command(
                kMenuOpen, UiText(L"切换输入法…")));
            menu.push_back(MenuItem::Command(
                kMenuImeSettings, UiText(L"语言和输入法设置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuEdit, UiText(L"图标配置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(
                kMenuRemove, UiText(L"从 Dock 移除")));
        }
        else if (item.kind == DockItemKind::SystemTray)
        {
            menu.push_back(MenuItem::Command(
                kMenuOpen,
                UiText(trayService_.IsPopupOpen() ? L"关闭控制中心" : L"打开控制中心")));
            menu.push_back(MenuItem::Command(
                kMenuTrayQuickSettings,
                UiText(L"快捷设置（网络/音量/蓝牙）")));
            menu.push_back(MenuItem::Command(
                kMenuTrayNotifications, UiText(L"通知中心")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuEdit, UiText(L"图标配置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(
                kMenuRemove, UiText(L"从 Dock 移除")));
        }
        else
        {
            if (item.kind == DockItemKind::StartButton)
            {
                menu.push_back(MenuItem::Submenu(
                    UiText(L"点击行为"),
                    {
                        MenuItem::Command(
                            kMenuStartActionDock, UiText(L"Dock 开始菜单"),
                            true, !config_.settings.startButtonSystemMenu),
                        MenuItem::Command(
                            kMenuStartActionSystem, UiText(L"系统开始菜单"),
                            true, config_.settings.startButtonSystemMenu),
                    }));
                menu.push_back(MenuItem::Separator());
                menu.push_back(MenuItem::Command(
                    kMenuComputerManagement, UiText(L"计算机管理")));
                menu.push_back(MenuItem::Command(kMenuTerminal, UiText(L"终端")));
                menu.push_back(MenuItem::Command(
                    kMenuTerminalAdmin, UiText(L"终端（管理员）")));
                menu.push_back(MenuItem::Command(
                    kMenuTaskManager, UiText(L"任务管理器")));
                menu.push_back(MenuItem::Command(kMenuRun, UiText(L"运行")));
                menu.push_back(MenuItem::Command(kMenuDesktop, UiText(L"桌面")));
                menu.push_back(MenuItem::Separator());
            }
            menu.push_back(MenuItem::Command(kMenuOpen, UiText(L"打开")));
            if (item.kind == DockItemKind::SearchButton)
            {
                std::vector<MenuItem> engines;
                for (int i = 0; i < web::kEngines; ++i)
                    engines.push_back(MenuItem::Command(kMenuGoogle + i,
                        UiText(web::Name(i)), true, config_.search.engine == i));
                menu.push_back(MenuItem::Submenu(UiText(L"搜索引擎"), std::move(engines)));
                menu.push_back(MenuItem::Command(kMenuSpotlight, UiText(L"聚焦搜索设置…")));
                menu.push_back(MenuItem::Separator());
            }
            menu.push_back(MenuItem::Command(kMenuEdit, UiText(L"图标配置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuRemove,
                                             UiText(L"从 Dock 移除")));
        }
    }
    else
    {
        menu.push_back(MenuItem::Command(
            kMenuToggleAutoHide,
            UiText(config_.settings.autoHide ? L"关闭隐藏" : L"启用隐藏")));
        const bool zoomOn = config_.settings.panelMode != PanelMode::Static;
        menu.push_back(MenuItem::Command(
            kMenuToggleZoom,
            UiText(zoomOn ? L"关闭放大" : L"启用放大")));

        menu.push_back(MenuItem::Submenu(UiText(L"置于屏幕上的位置"),
            {
                MenuItem::Command(kMenuEdgeLeft, UiText(L"左侧"), true,
                                  config_.settings.dockEdge == DockEdge::Left),
                MenuItem::Command(kMenuEdgeBottom, UiText(L"底部"), true,
                                  config_.settings.dockEdge == DockEdge::Bottom),
                MenuItem::Command(kMenuEdgeRight, UiText(L"右侧"), true,
                                  config_.settings.dockEdge == DockEdge::Right),
                MenuItem::Command(kMenuEdgeTop, UiText(L"顶部"), true,
                                  config_.settings.dockEdge == DockEdge::Top),
            }));

        menu.push_back(MenuItem::Submenu(UiText(L"最小化时使用"),
            {
                MenuItem::Command(kMenuMinimizeGenie, UiText(L"神奇效果"), true,
                                  config_.settings.genieMinimize),
                MenuItem::Command(kMenuMinimizeScale, UiText(L"缩放效果"), true,
                                  !config_.settings.genieMinimize),
            }));

        menu.push_back(MenuItem::Separator());

        std::vector<MenuItem> dockApps;
        auto addBuiltInMenu = [&](UINT cmdId, const wchar_t* label,
                                  DockItemKind kind, SystemDockGlyph glyph)
        {
            MenuItem entry = MenuItem::Command(
                cmdId, UiText(label), true, HasBuiltInDockItem(kind));
            ComPtr<IWICBitmap> bmp = CreateSystemDockGlyph(
                icons_.Factory(), glyph);
            entry.icon = AsBitmapSource(bmp.Get());
            dockApps.push_back(std::move(entry));
        };
        addBuiltInMenu(kMenuToggleDockStart, L"开始菜单",
                       DockItemKind::StartButton, SystemDockGlyph::Start);
        addBuiltInMenu(kMenuToggleDockSearch, L"搜索",
                       DockItemKind::SearchButton, SystemDockGlyph::Search);
        addBuiltInMenu(kMenuToggleDockClock, L"数字时钟",
                       DockItemKind::ClockWidget, SystemDockGlyph::Clock);
        addBuiltInMenu(kMenuToggleDockSettings, L"系统设置",
                       DockItemKind::SystemSettings, SystemDockGlyph::Settings);
        addBuiltInMenu(kMenuToggleDockTray, L"控制中心",
                       DockItemKind::SystemTray, SystemDockGlyph::SystemTray);
        addBuiltInMenu(kMenuToggleDockIme, L"输入法切换",
                       DockItemKind::ImeSwitcher, SystemDockGlyph::Ime);
        {
            MenuItem explorerEntry = MenuItem::Command(
                kMenuToggleDockExplorer, UiText(L"文件浏览器"), true,
                HasBuiltInDockItem(DockItemKind::FileExplorer));
            ComPtr<IWICBitmap> explorerBmp =
                icons_.Inspect(WindowsExplorerPath(), 48).icon;
            explorerEntry.icon = AsBitmapSource(explorerBmp.Get());
            dockApps.push_back(std::move(explorerEntry));
        }
        {
            auto downloads = MenuItem::Command(kMenuToggleDownloads, UiText(L"下载"), true,
                HasBuiltInDockItem(DockItemKind::DownloadsWidget));
            auto icon = icons_.LoadDownloadsIcon(48);
            downloads.icon = AsBitmapSource(icon.Get());
            dockApps.push_back(std::move(downloads));
        }
        {
            MenuItem trashEntry = MenuItem::Command(
                kMenuToggleDockTrash, UiText(L"回收站"), true,
                HasBuiltInDockItem(DockItemKind::TrashWidget));
            ComPtr<IWICBitmap> trashBmp =
                (trashItemCount_ > 0 && trashFullIcon_)
                ? trashFullIcon_ : trashEmptyIcon_;
            trashEntry.icon = AsBitmapSource(trashBmp.Get());
            dockApps.push_back(std::move(trashEntry));
        }
        menu.push_back(MenuItem::Submenu(UiText(L"内置应用"),
                                         std::move(dockApps)));

        {
            MenuItem addCol = MenuItem::Command(
                kMenuAddCollection, UiText(L"新建集合"));
            ComPtr<IWICBitmap> colBmp = CreateSystemDockGlyph(
                icons_.Factory(), SystemDockGlyph::Collection);
            addCol.icon = AsBitmapSource(colBmp.Get());
            menu.push_back(std::move(addCol));
        }

        menu.push_back(MenuItem::Separator());
        menu.push_back(MenuItem::Command(kMenuSettings, UiText(L"Dock设置…")));
        menu.push_back(MenuItem::Command(kMenuExit, UiText(L"退出Dock")));
    }

    menuIndex_ = index;

    const RECT bounds = window_.GetBounds();
    const D2D1_POINT_2F physical = dockTransform_.ToPhysical(x, y);
    POINT screen{};
    screen.x = bounds.left + static_cast<LONG>(std::lround(physical.x));
    screen.y = bounds.top + static_cast<LONG>(std::lround(physical.y));

    const UINT command = RunMenu(menu, screen);
    if (command != 0)
    {
        HandleMenuCommand(command);
    }
    menuRunningCandidates_.clear();
    menuRecentFolders_.clear();
}

void App::ShowTrayMenu()
{
    using ui::MenuItem;

    // Tray menu is the "home" for global actions: dock settings, picking a
    // display, language and quitting. Adding apps lives in the dock
    // blank-area menu and drag & drop.
    std::vector<MenuItem> menu;
    menu.push_back(MenuItem::Command(kMenuSettings, UiText(L"Dock 设置…")));
    AppendMonitorMenu(menu);
    menu.push_back(MenuItem::Submenu(UiText(L"语言"),
        {
            MenuItem::Command(kMenuLanguageChinese, L"简体中文", true,
                              !config_.settings.englishLanguage),
            MenuItem::Command(kMenuLanguageEnglish, L"English", true,
                              config_.settings.englishLanguage),
        }));
    menu.push_back(MenuItem::Separator());
    menu.push_back(MenuItem::Command(kMenuAbout, UiText(L"关于")));
    menu.push_back(MenuItem::Separator());
    menu.push_back(MenuItem::Command(kMenuExit, UiText(L"退出Dock")));

    POINT cursor{};
    GetCursorPos(&cursor);

    ui::MenuOptions options;
    options.alignRight = true;
    options.alignBottom = true;
    const UINT command = RunMenu(menu, cursor, options);
    if (command != 0)
    {
        HandleMenuCommand(command);
    }
}

void App::HandleMenuCommand(UINT id)
{
    if (id >= kMenuRecentFolderBase && id < kMenuRecentFolderBase + 32)
    {
        const size_t recentIndex = static_cast<size_t>(id - kMenuRecentFolderBase);
        if (recentIndex < menuRecentFolders_.size())
        {
            const std::wstring folderPath = menuRecentFolders_[recentIndex];
            RecordRecentExplorerFolder(folderPath);
            QueueShellQuery<int>([folderPath]()
            {
                AppLauncher::Open(folderPath);
                return 0;
            });
        }
        menuRecentFolders_.clear();
        menuIndex_ = -1;
        return;
    }

    if (id >= kMenuAddRunningBase
        && id < kMenuCollectionRemoveEntryBase)
    {
        AddRunningApplication(static_cast<size_t>(id - kMenuAddRunningBase));
        menuRunningCandidates_.clear();
        menuIndex_ = -1;
        return;
    }

    if (id >= kMenuCollectionRemoveEntryBase
        && id < kMenuCollectionItemBase)
    {
        if (menuIndex_ >= 0)
        {
            RemoveEntryFromCollection(
                static_cast<size_t>(menuIndex_),
                static_cast<size_t>(id - kMenuCollectionRemoveEntryBase));
        }
        menuIndex_ = -1;
        return;
    }

    switch (id)
    {
    case kMenuOpen:
        if (menuIndex_ >= 0 && static_cast<size_t>(menuIndex_) < items_.size())
        {
            const size_t index = static_cast<size_t>(menuIndex_);
            const auto& item = *items_[index];
            // Only the explicit "Open new window" action bypasses reuse.
            LaunchApplication(index, item.running || item.kind == DockItemKind::RunningTransient);
        }

        break;

    case kMenuAddCollection:
        ShowCreateCollectionDialog();
        break;

    case kMenuEditCollection:
        if (menuIndex_ >= 0
            && EditItem(static_cast<size_t>(menuIndex_), 0))
        {
            SaveConfiguration();
            UpdateSurfaceAndGeometry();
            WakeAnimation();
        }
        break;

    case kMenuCollectionOpenFolder:
        if (menuIndex_ >= 0
            && menuIndex_ < static_cast<int>(items_.size()))
        {
            AppLauncher::Open(
                items_[static_cast<size_t>(menuIndex_)]->targetPath);
        }
        break;

    case kMenuCollectionRefresh:
        if (menuIndex_ >= 0
            && menuIndex_ < static_cast<int>(items_.size()))
        {
            RefreshCollectionPreview(
                *items_[static_cast<size_t>(menuIndex_)], true);
            SaveConfiguration();
            WakeAnimation();
        }
        break;

    case kMenuCollectionAddFiles:
        if (menuIndex_ >= 0
            && menuIndex_ < static_cast<int>(items_.size()))
        {
            const std::wstring targetId =
                items_[static_cast<size_t>(menuIndex_)]->id;
            const std::vector<std::wstring> files = PickCollectionFiles();
            const int resolvedIndex = FindItemIndex(items_, targetId.c_str());
            if (resolvedIndex >= 0 && !files.empty())
            {
                AddPathsToCollection(static_cast<size_t>(resolvedIndex), files);
            }
        }
        break;

    case kMenuCollectionAddFolderEntry:
        if (menuIndex_ >= 0
            && menuIndex_ < static_cast<int>(items_.size()))
        {
            const std::wstring targetId =
                items_[static_cast<size_t>(menuIndex_)]->id;
            const std::wstring folder = PickFolder(UiText(L"选择文件夹"));
            const int resolvedIndex = FindItemIndex(items_, targetId.c_str());
            if (resolvedIndex >= 0 && !folder.empty())
            {
                AddPathsToCollection(
                    static_cast<size_t>(resolvedIndex), {folder});
            }
        }
        break;

    case kMenuOpenFolder:
        if (menuIndex_ >= 0)
        {
            const DockItem& item =
                *items_[static_cast<size_t>(menuIndex_)];
            const std::wstring& path = item.resolvedPath.empty()
                ? item.targetPath : item.resolvedPath;
            AppLauncher::RevealInExplorer(path);
        }

        break;

    case kMenuPinRunning:
        if (menuIndex_ >= 0
            && menuIndex_ < static_cast<int>(items_.size()))
        {
            const DockItem& item =
                *items_[static_cast<size_t>(menuIndex_)];
            if (item.kind == DockItemKind::RunningTransient)
            {
                const std::wstring path = item.resolvedPath.empty()
                    ? item.targetPath : item.resolvedPath;
                AddApplication(path, item.runtimeAppUserModelId);
            }
        }

        break;

    case kMenuToggleDockStart:
        ToggleBuiltInDockApp(DockItemKind::StartButton);
        break;

    case kMenuStartActionDock:
    case kMenuStartActionSystem:
        config_.settings.startButtonSystemMenu = (id == kMenuStartActionSystem);
        SaveConfiguration();
        break;

    case kMenuComputerManagement:
        AppLauncher::Open(SystemToolPath(L"compmgmt.msc"));
        break;

    case kMenuTerminal:
    case kMenuTerminalAdmin:
        OpenSystemTerminal(window_.Handle(), id == kMenuTerminalAdmin);
        break;

    case kMenuTaskManager:
        AppLauncher::Open(SystemToolPath(L"Taskmgr.exe"));
        break;

    case kMenuRun:
        SendWinKeyCombo('R');
        break;

    case kMenuDesktop:
        SendWinKeyCombo('D');
        break;

    case kMenuToggleDockSearch:
        ToggleBuiltInDockApp(DockItemKind::SearchButton);
        break;

    case kMenuToggleDockClock:
        ToggleBuiltInDockApp(DockItemKind::ClockWidget);
        break;

    case kMenuToggleDownloads:
        ToggleBuiltInDockApp(DockItemKind::DownloadsWidget);
        previewFolders_.clear();
        SyncDirectoryWatches();
        RefreshDownloadStack();
        break;
    case kMenuDownloadsSettings:
        ShowDownloadsSettings();
        break;

    case kMenuToggleDockTrash:
        ToggleBuiltInDockApp(DockItemKind::TrashWidget);
        break;

    case kMenuToggleDockSettings:
        ToggleBuiltInDockApp(DockItemKind::SystemSettings);
        break;

    case kMenuToggleDockExplorer:
        ToggleBuiltInDockApp(DockItemKind::FileExplorer);
        break;

    case kMenuToggleDockTray:
        ToggleBuiltInDockApp(DockItemKind::SystemTray);
        break;

    case kMenuToggleDockIme:
        ToggleBuiltInDockApp(DockItemKind::ImeSwitcher);
        break;

    case kMenuImeToggleNative:
    {
        HWND target = TargetWindowForIme();
        if (target && IsWindow(target))
        {
            HWND imeWnd = ImmGetDefaultIMEWnd(target);
            if (imeWnd)
            {
                DWORD_PTR convMode = 0;
                constexpr WPARAM kImcGetConversionMode = 0x0001;
                constexpr WPARAM kImcSetConversionMode = 0x0002;
                if (SendMessageTimeoutW(imeWnd, WM_IME_CONTROL,
                                        kImcGetConversionMode, 0,
                                        SMTO_ABORTIFHUNG, 50, &convMode))
                {
                    const LPARAM nextMode = (convMode & IME_CMODE_NATIVE)
                        ? static_cast<LPARAM>(convMode & ~IME_CMODE_NATIVE)
                        : static_cast<LPARAM>(convMode | IME_CMODE_NATIVE);
                    DWORD_PTR ignored = 0;
                    SendMessageTimeoutW(imeWnd, WM_IME_CONTROL,
                                        kImcSetConversionMode, nextMode,
                                        SMTO_ABORTIFHUNG, 50, &ignored);
                }
            }
        }
        RefreshImeSwitcher(true);
        break;
    }

    case kMenuImeSettings:
        ShellExecuteW(nullptr, L"open", L"ms-settings:regionlanguage",
                      nullptr, nullptr, SW_SHOWNORMAL);
        break;

    case kMenuSystemTrayPeek:
        ToggleCustomTrayPopup(-1);
        break;

    case kMenuTrayQuickSettings:
        SendWinKeyCombo('A');
        break;

    case kMenuTrayNotifications:
        SendWinKeyCombo('N');
        break;

    case kMenuTraySettings:
        ShellExecuteW(nullptr, L"open", L"ms-settings:taskbar",
                      nullptr, nullptr, SW_SHOWNORMAL);
        break;

    case kMenuEmptyTrash:
        EmptyTrash();
        break;

    case kMenuTrashStorage:
        ShellExecuteW(nullptr, L"open", L"ms-settings:storagesense",
                      nullptr, nullptr, SW_SHOWNORMAL);
        break;

    case kMenuTrashProperties:
        OpenTrashProperties();
        break;

    case kMenuRemove:
        if (menuIndex_ >= 0)
        {
            RemoveApplication(static_cast<size_t>(menuIndex_));
        }

        break;

    case kMenuQuitApp:
        if (menuIndex_ >= 0)
        {
            QuitApplication(static_cast<size_t>(menuIndex_));
        }

        break;

    case kMenuEdit:
        if (menuIndex_ >= 0)
        {
            const int page = items_[static_cast<size_t>(menuIndex_)]->kind
                    == DockItemKind::Collection
                ? 1 : 0;
            if (EditItem(static_cast<size_t>(menuIndex_), page))
            {
                SaveConfiguration();
                UpdateSurfaceAndGeometry();
                WakeAnimation();
            }
        }

        break;

    case kMenuSpotlight:
        ShowSearchSettings();
        break;
    case kMenuGoogle:
    case kMenuBing:
    case kMenuBaidu:
        config_.search.engine = static_cast<int>(id - kMenuGoogle);
        launcher_.ConfigureSearch(config_.search);
        SaveConfiguration();
        break;

    case kMenuSettings:
        if (ShowSettings())
        {
            ApplySettings();
        }

        break;

    case kMenuLanguageChinese:
    case kMenuLanguageEnglish:
        config_.settings.englishLanguage = id == kMenuLanguageEnglish;
        for (auto& item : items_)
        {
            if (item->kind == DockItemKind::StartButton)
            {
                item->name = UiText(L"开始");
            }
            else if (item->kind == DockItemKind::SearchButton)
            {
                item->name = UiText(L"搜索");
            }
            else if (item->kind == DockItemKind::SystemSettings)
            {
                item->name = UiText(L"系统设置");
            }
            else if (item->kind == DockItemKind::FileExplorer)
            {
                item->name = UiText(L"文件浏览器");
            }
        }
        clockDay_ = -1;
        RefreshClock();
        RefreshTrash(true);
        SaveConfiguration();
        needsRender_ = true;
        break;

    case kMenuAbout:
        // "About" is the last page of the settings window.
        if (ShowSettings(kSettingsAboutPage))
        {
            ApplySettings();
        }

        break;

    case kMenuAdd:
    {
        const std::vector<std::wstring> paths = PickApplicationFiles();
        for (const std::wstring& path : paths)
        {
            AddApplication(path);
        }

        break;
    }

    case kMenuToggleAutoHide:
        config_.settings.autoHide = !config_.settings.autoHide;
        if (config_.settings.autoHide)
        {
            config_.settings.floatingMode = false;
        }
        SaveConfiguration();
        if (config_.settings.autoHide)
        {
            window_.RemoveAppBarReservation();
        }
        Render();
        WakeAnimation();
        break;

    case kMenuToggleZoom:
        config_.settings.panelMode =
            (config_.settings.panelMode == PanelMode::Static)
                ? PanelMode::Elastic : PanelMode::Static;
        SaveConfiguration();
        RebuildMetrics();
        Render();
        WakeAnimation();
        break;

    case kMenuEdgeLeft:
    case kMenuEdgeBottom:
    case kMenuEdgeRight:
    case kMenuEdgeTop:
    {
        const DockEdge nextEdge = id == kMenuEdgeLeft ? DockEdge::Left
            : id == kMenuEdgeRight ? DockEdge::Right
            : id == kMenuEdgeTop ? DockEdge::Top : DockEdge::Bottom;
        if (config_.settings.dockEdge != nextEdge)
        {
            window_.RemoveAppBarReservation();
            config_.settings.dockEdge = nextEdge;
            SaveConfiguration();
            UpdateBottomTaskbarBlocking();
            RebuildMetrics();
            Render();
            WakeAnimation();
        }
        break;
    }

    case kMenuMinimizeGenie:
    case kMenuMinimizeScale:
    {
        const bool genie = (id == kMenuMinimizeGenie);
        config_.settings.genieMinimize = genie;
        if (genie)
        {
            GenieEffect::SetSystemMinimizeAnimation(false);
            GenieEffect::SetMinimizeInterceptHook(
                true, window_.Handle(), DockWindow::kGenieMinimizeRequest);
        }
        else
        {
            GenieEffect::SetMinimizeInterceptHook(false, nullptr, 0);
            GenieEffect::ClearCache();
            GenieEffect::RestoreSystemMinimizeAnimation();
        }
        SaveConfiguration();
        break;
    }

    case kMenuExit:
        if (ShowAlert(UiText(L"退出 Dock"),
                      UiText(L"确定要退出 LightDock 吗？退出后将恢复系统任务栏。"),
                      UiText(L"退出"), UiText(L"取消")))
        {
            if (window_.Handle())
            {
                PostMessageW(window_.Handle(), WM_CLOSE, 0, 0);
            }
        }
        break;

    default:
        if (id >= kMenuImeLayoutBase)
        {
            const size_t idx = static_cast<size_t>(id - kMenuImeLayoutBase);
            if (idx < menuImeProfiles_.size())
            {
                const auto& prof = menuImeProfiles_[idx];
                constexpr DWORD kTfIppmfForProcess = 0x10000000;
                constexpr DWORD kTfIppmfForSession = 0x20000000;
                constexpr DWORD kTfIppmfDontCareCurrentInputLanguage = 0x00000004;
                ComPtr<ITfInputProcessorProfiles> profiles;
                ComPtr<ITfInputProcessorProfileMgr> mgr;
                if (SUCCEEDED(CoCreateInstance(
                        CLSID_TF_InputProcessorProfiles, nullptr,
                        CLSCTX_INPROC_SERVER,
                        IID_ITfInputProcessorProfiles,
                        reinterpret_cast<void**>(profiles.AddressOf())))
                    && SUCCEEDED(profiles->QueryInterface(
                           IID_ITfInputProcessorProfileMgr,
                           reinterpret_cast<void**>(mgr.AddressOf()))))
                {
                    HRESULT hr = mgr->ActivateProfile(
                        prof.profileType, prof.langid, prof.clsid,
                        prof.guidProfile, prof.hkl,
                        kTfIppmfForSession | kTfIppmfDontCareCurrentInputLanguage);
                    if (FAILED(hr))
                    {
                        mgr->ActivateProfile(
                            prof.profileType, prof.langid, prof.clsid,
                            prof.guidProfile, prof.hkl,
                            kTfIppmfForProcess | kTfIppmfDontCareCurrentInputLanguage);
                    }
                    if (prof.profileType == TF_PROFILETYPE_INPUTPROCESSOR)
                    {
                        profiles->ChangeCurrentLanguage(prof.langid);
                        profiles->ActivateLanguageProfile(
                            prof.clsid, prof.langid, prof.guidProfile);
                    }
                }
                if (prof.hkl)
                {
                    HWND target = TargetWindowForIme();
                    if (target && IsWindow(target))
                    {
                        PostMessageW(target, WM_INPUTLANGCHANGEREQUEST, 0,
                                     reinterpret_cast<LPARAM>(prof.hkl));
                    }
                    ActivateKeyboardLayout(prof.hkl, KLF_SETFORPROCESS);
                }
                RefreshImeSwitcher(true);
            }
            else if (idx < menuImeLayouts_.size())
            {
                HKL targetHkl = menuImeLayouts_[idx];
                HWND target = TargetWindowForIme();
                if (target && IsWindow(target))
                {
                    PostMessageW(target, WM_INPUTLANGCHANGEREQUEST, 0,
                                 reinterpret_cast<LPARAM>(targetHkl));
                }
                ActivateKeyboardLayout(targetHkl, KLF_SETFORPROCESS);
                RefreshImeSwitcher(true);
            }
        }
        else if (id >= kMenuMonitorBase)
        {
            SelectMonitor(static_cast<int>(id - kMenuMonitorBase));
        }

        break;
    }

    menuIndex_ = -1;
}

void App::ShowImeMenu(size_t itemIndex)
{
    using ui::MenuItem;
    if (itemIndex >= items_.size())
    {
        return;
    }

    HWND target = TargetWindowForIme();
    HKL activeLayout = nullptr;
    std::wstring label;
    bool isChinese = false;
    bool nativeMode = false;
    QueryImeStatus(target, activeLayout, label, isChinese, nativeMode);

    menuImeCanToggleNative_ = isChinese;
    menuImeNative_ = nativeMode;
    EnsureImeProfilesCached(true);
    menuImeProfiles_ = cachedImeProfiles_;
    menuImeLayouts_.clear();

    std::vector<MenuItem> menu;
    if (!menuImeProfiles_.empty())
    {
        for (size_t i = 0; i < menuImeProfiles_.size(); ++i)
        {
            const auto& prof = menuImeProfiles_[i];
            std::wstring title = prof.profileName;
            if (!prof.languageName.empty() && prof.languageName != prof.profileName)
            {
                title += L"  —  " + prof.languageName;
            }
            MenuItem entry = MenuItem::Command(
                static_cast<UINT>(kMenuImeLayoutBase + i),
                title, true, prof.isActive);
            if (prof.icon)
            {
                entry.icon = AsBitmapSource(prof.icon.Get());
            }
            menu.push_back(std::move(entry));
        }
        menu.push_back(MenuItem::Separator());
    }
    else
    {
        const int count = GetKeyboardLayoutList(0, nullptr);
        if (count > 0)
        {
            menuImeLayouts_.resize(static_cast<size_t>(count));
            const int actual = GetKeyboardLayoutList(count, menuImeLayouts_.data());
            if (actual > 0)
            {
                menuImeLayouts_.resize(static_cast<size_t>(actual));
            }
            else
            {
                menuImeLayouts_.clear();
            }
        }

        for (size_t i = 0; i < menuImeLayouts_.size(); ++i)
        {
            const HKL hkl = menuImeLayouts_[i];
            const LANGID langId = LOWORD(reinterpret_cast<uintptr_t>(hkl));
            const LCID lcid = MAKELCID(langId, SORT_DEFAULT);
            wchar_t display[128]{};
            if (GetLocaleInfoW(lcid, LOCALE_SLOCALIZEDDISPLAYNAME,
                               display, ARRAYSIZE(display)) <= 0)
            {
                if (GetLocaleInfoW(lcid, LOCALE_SENGLISHDISPLAYNAME,
                                   display, ARRAYSIZE(display)) <= 0)
                {
                    swprintf(display, ARRAYSIZE(display), L"0x%04X", langId);
                }
            }
            menu.push_back(MenuItem::Command(
                static_cast<UINT>(kMenuImeLayoutBase + i),
                display, true, hkl == activeLayout));
        }
        if (!menu.empty())
        {
            menu.push_back(MenuItem::Separator());
        }
    }

    if (menuImeCanToggleNative_)
    {
        menu.push_back(MenuItem::Command(
            kMenuImeToggleNative,
            UiText(menuImeNative_ ? L"切换为英文模式" : L"切换为中文模式")));
        menu.push_back(MenuItem::Separator());
    }
    menu.push_back(MenuItem::Command(
        kMenuImeSettings, UiText(L"语言和输入法设置…")));

    const RECT itemRect = ScreenRectForItem(items_[itemIndex].get());
    POINT anchor{
        (itemRect.left + itemRect.right) / 2,
        config_.settings.dockEdge == DockEdge::Top
            ? itemRect.bottom + 8
            : itemRect.top - 8
    };
    if (config_.settings.dockEdge == DockEdge::Left)
    {
        anchor.x = itemRect.right + 8;
        anchor.y = (itemRect.top + itemRect.bottom) / 2;
    }
    else if (config_.settings.dockEdge == DockEdge::Right)
    {
        anchor.x = itemRect.left - 8;
        anchor.y = (itemRect.top + itemRect.bottom) / 2;
    }

    ui::MenuOptions options;
    if (config_.settings.dockEdge == DockEdge::Bottom)
    {
        options.alignCenterX = true;
        options.alignBottom = true;
    }
    else if (config_.settings.dockEdge == DockEdge::Top)
    {
        options.alignCenterX = true;
    }
    else if (config_.settings.dockEdge == DockEdge::Right)
    {
        options.alignRight = true;
    }
    const UINT cmd = RunMenu(menu, anchor, options);
    if (cmd != 0)
    {
        HandleMenuCommand(cmd);
    }
}


std::wstring App::PickFile(const wchar_t* title,
                            const COMDLG_FILTERSPEC* filters,
                            UINT filterCount)
{
    const std::vector<std::wstring> paths =
        PickFiles(title, filters, filterCount, false);
    return paths.empty() ? std::wstring() : paths.front();
}

std::vector<std::wstring> App::PickFiles(
    const wchar_t* title, const COMDLG_FILTERSPEC* filters,
    UINT filterCount, bool allowMultiSelect,
    const std::wstring& initialDir)
{
    std::vector<std::wstring> paths;
    ComPtr<IFileOpenDialog> dialog;

    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(dialog.AddressOf()))))
    {
        return paths;
    }

    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options)))
    {
        dialog->SetOptions(options
                           | FOS_FORCEFILESYSTEM
                           | FOS_FILEMUSTEXIST
                           | FOS_PATHMUSTEXIST
                           | FOS_NOCHANGEDIR
                           | FOS_DONTADDTORECENT
                           | (allowMultiSelect
                                  ? static_cast<DWORD>(FOS_ALLOWMULTISELECT)
                                  : 0u));
    }

    dialog->SetFileTypes(filterCount, filters);
    dialog->SetFileTypeIndex(1);
    dialog->SetTitle(title);

    if (!initialDir.empty())
    {
        EnsureDirectoryExists(initialDir);
        ComPtr<IShellItem> folderItem;
        if (SUCCEEDED(SHCreateItemFromParsingName(
                initialDir.c_str(), nullptr,
                IID_PPV_ARGS(folderItem.AddressOf())))
            && folderItem)
        {
            dialog->SetFolder(folderItem.Get());
        }
    }

    if (FAILED(dialog->Show(ActiveDialogOwner(window_.Handle()))))
    {
        return paths;
    }

    ComPtr<IShellItemArray> results;
    if (FAILED(dialog->GetResults(results.AddressOf())))
    {
        return paths;
    }

    DWORD count = 0;
    if (FAILED(results->GetCount(&count)))
    {
        return paths;
    }

    paths.reserve(count);
    for (DWORD i = 0; i < count; ++i)
    {
        ComPtr<IShellItem> result;
        if (FAILED(results->GetItemAt(i, result.AddressOf())))
        {
            continue;
        }

        wchar_t* path = nullptr;
        if (FAILED(result->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path)
        {
            continue;
        }

        paths.emplace_back(path);
        CoTaskMemFree(path);
    }

    return paths;
}

std::vector<std::wstring> App::PickApplicationFiles()
{
    const COMDLG_FILTERSPEC filters[] =
    {
        {L"应用程序 (*.exe; *.lnk)", L"*.exe;*.lnk"},
        {L"所有文件 (*.*)", L"*.*"},
    };

    return PickFiles(L"添加应用到 LightDock", filters,
                     ARRAYSIZE(filters), true);
}

std::wstring App::PickFolder(const wchar_t* title)
{
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(dialog.AddressOf()))))
    {
        return {};
    }

    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options)))
    {
        dialog->SetOptions(options
                           | FOS_PICKFOLDERS
                           | FOS_FORCEFILESYSTEM
                           | FOS_PATHMUSTEXIST
                           | FOS_NOCHANGEDIR
                           | FOS_DONTADDTORECENT);
    }
    if (title)
    {
        dialog->SetTitle(title);
    }
    if (FAILED(dialog->Show(ActiveDialogOwner(window_.Handle()))))
    {
        return {};
    }

    ComPtr<IShellItem> result;
    if (FAILED(dialog->GetResult(result.AddressOf())) || !result)
    {
        return {};
    }

    wchar_t* path = nullptr;
    std::wstring folder;
    if (SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path)
    {
        folder = path;
        CoTaskMemFree(path);
    }
    return folder;
}

std::vector<std::wstring> App::PickCollectionFiles()
{
    const COMDLG_FILTERSPEC filters[] =
    {
        {L"所有文件 (*.*)", L"*.*"},
        {L"应用与快捷方式 (*.exe; *.lnk; *.url)", L"*.exe;*.lnk;*.url"},
    };

    return PickFiles(UiText(L"添加到合集"), filters, ARRAYSIZE(filters), true);
}


} // namespace ld
