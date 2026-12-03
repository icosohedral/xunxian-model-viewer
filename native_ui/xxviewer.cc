// 模型查看器的游戏内地图面板（模块 ui_xxviewer）。
// 插件每隔 0.1 秒经 ui.c 的 XXV_Poll 调 xxv_poll 取走玩家点的地图编号，自己载入地图，
// 再用 XXV_SetMap 把结果告诉面板。地图表由 native_ui.py 从 maps.json 生成，顺序和
// release/xxviewer_maps.txt 一致。

int xxv_offset = 0;
int xxv_total = 0;
int xxv_request = 0;
int xxv_current = -1;

ui_control* xxv_child(const wchar_t* name)
{
    ui_control* sect = ui.find_control(L"group:xxviewer");
    if (sect == NULL) return NULL;
    ui_control* p = sect->deep_find_child(name);
    return p;
}

// 界面上要显示的中文都写在 xxviewer.xml 的 xxv_text 里（XML 是 UTF-8，不受代码页影响）
ui_string xxv_text(const wchar_t* name)
{
    ui_string s;
    ui_label* lb = <ui_label*>(xxv_child(name));
    if (lb != NULL) s = lb->get_text();
    return s;
}

ui_string xxv_labels()
{
    ui_string s;
    for (int i = 0; i < @@NDATA@@; ++i)
    {
        ui_string name;
        name.format(L"xxv_data_%d", i);
        s += xxv_text(name.c_str());
    }
    return s;
}

// 地图表每项是「显示名~载入图1*载入图2」，载入图取自 scn_info 第 37 列（游戏的 ScnInfo_Loading）
ui_string xxv_name(const ui_string& entry)
{
    variant parts = variant(entry).split_to_array(L'~');
    ui_string s = parts.get(0).to_string();
    return s;
}

// 列表顶上的一行：平时是「当前地图：xxx」，载入中 / 失败时显示提示
void xxv_set_title(const ui_string& text)
{
    ui_label* title = <ui_label*>(xxv_child(L"xxv_title"));
    if (title != NULL) title->set_text(text);
}

void xxv_update_title()
{
    ui_string text = xxv_text(L"xxv_msg_title");
    if (xxv_current < 0)
    {
        text += xxv_text(L"xxv_msg_nomap");
    }
    else
    {
        variant labels = variant(xxv_labels()).split_to_array(L'|');
        text += xxv_name(labels.get(xxv_current).to_string());
    }
    xxv_set_title(text);
}

void xxv_render()
{
    ui_control* list = xxv_child(L"xxv_list");
    if (list == NULL) return;
    ui_rich_box* search = <ui_rich_box*>(list->deep_find_child(L"xxv_search"));
    ui_string query = search->get_text();
    variant labels = variant(xxv_labels()).split_to_array(L'|');
    int count = 0;
    int shown = 0;
    for (int i = 0, n = labels.size(); i < n; ++i)
    {
        ui_string label = xxv_name(labels.get(i).to_string());
        if (!query.empty() && label.find(query) == -1) continue;
        if (count >= xxv_offset && shown < @@NROWS@@)
        {
            ui_string row_name;
            row_name.format(L"xxv_row_%d", shown);
            ui_image_button* row = <ui_image_button*>(list->deep_find_child(row_name));
            if (row != NULL)
            {
                row->set_text(label);
                if (i == xxv_current) row->set_text_color(0xFFFFD700);   // 当前地图用金色
                else row->set_text_color(0xFFFFFFFF);
                row->set_var(variant(i));
                row->visible(true);
            }
            ++shown;
        }
        ++count;
    }
    xxv_total = count;
    for (int k = shown; k < @@NROWS@@; ++k)
    {
        ui_string row_name;
        row_name.format(L"xxv_row_%d", k);
        ui_control* row = list->deep_find_child(row_name);
        if (row != NULL) row->visible(false);
    }
    // 「当前页2/21 (总242)」
    ui_string page;
    if (count == 0)
    {
        page = xxv_text(L"xxv_msg_none");
    }
    else
    {
        ui_string part;
        page = xxv_text(L"xxv_msg_page");
        part.format(L"%d/%d (", xxv_offset / @@NROWS@@ + 1, (count + @@NROWS@@ - 1) / @@NROWS@@);
        page += part;
        page += xxv_text(L"xxv_msg_total");
        part.format(L"%d)", count);
        page += part;
    }
    <ui_label*>(list->deep_find_child(L"xxv_page"))->set_text(page);
}

// 面板挂在登录界面里。native_ui.py 把登录界面原有的内容包进了 xxv_login，藏起它就只剩面板
void xxv_hide_login()
{
    ui_control* login = ui.find_control(L"section:user_entry");
    if (login == NULL) return;
    ui_control* p = login->deep_find_child(L"xxv_login");
    if (p != NULL) p->visible(false);
}

void xxv_open()
{
    ui_control* sect = ui.find_control(L"group:xxviewer");
    if (sect == NULL) return;
    xxv_hide_login();
    sect->visible(true);
    xxv_hide_child(L"xxc_list");
    xxv_child(L"xxv_list")->visible(true);
    xxv_update_title();
    xxv_render();
}

void xxv_hide_child(const wchar_t* name)
{
    ui_control* p = xxv_child(name);
    if (p != NULL) p->visible(false);
}

void xxv_toggle_list()
{
    ui_control* list = xxv_child(L"xxv_list");
    if (list == NULL) return;
    if (list->visible())
    {
        list->visible(false);
    }
    else
    {
        xxv_hide_child(L"xxc_list");
        list->visible(true);
        xxv_update_title();
        xxv_render();
    }
}

// 0 关闭面板，1 打开面板（同时隐藏登录界面），2 切换地图列表
void xxv_show(void* p)
{
    int mode = <int>(p);
    ui_control* sect = ui.find_control(L"group:xxviewer");
    if (sect == NULL) return;
    if (mode == 0)
    {
        sect->visible(false);
        return;
    }
    if (mode == 1 || !sect->visible())
    {
        xxv_open();
        return;
    }
    xxv_toggle_list();
}

// 返回值：低 16 位 = 请求载入的地图编号 + 1（0 表示没有），第 16 位 = 列表是否打开
void* xxv_poll()
{
    int r = xxv_request;
    xxv_request = 0;
    ui_control* sect = ui.find_control(L"group:xxviewer");
    ui_control* list = xxv_child(L"xxv_list");
    ui_control* clist = xxv_child(L"xxc_list");
    if (sect != NULL && list != NULL && clist != NULL)
    {
        if (sect->visible() && (list->visible() || clist->visible())) r = r + 65536;
    }
    return <void*>(r);
}

// 显示载入画面。背景图的选法照抄 group/areatrans_load 的 show_load_ui
void xxv_loading(void* p)
{
    int idx = <int>(p);
    ui_control* ld = xxv_child(L"xxv_loading");
    if (ld == NULL) return;
    variant labels = variant(xxv_labels()).split_to_array(L'|');
    ui_string name;
    ui_string imgs;
    if (idx >= 0 && idx < labels.size())
    {
        variant parts = variant(labels.get(idx).to_string()).split_to_array(L'~');
        name = parts.get(0).to_string();
        if (parts.size() > 1) imgs = parts.get(1).to_string();
    }
    ui_string img_name;
    if (!imgs.empty())
    {
        variant v = variant(imgs).split_to_array(L'*');
        if (!v.empty()) img_name = v.get((ui.sys_tick() / 37) % v.size()).to_string();
    }
    if (img_name.empty()) img_name.format(L"%.2d", (ui.sys_tick() / 13) % 4);
    int image_type = 0;
    ug_excel_table loading_tb = ug.excel(1539);
    for (int i = 0, n = loading_tb.size(); i < n; ++i)
    {
        ug_excel_line line = loading_tb.get(i);
        if (line.get_string(0) == img_name) image_type = line.get_int(2);
    }
    ui_string img_file;
    if (image_type == 1)
        img_file.format(L"image/loading/backdrop/%s_0.png?image/loading/backdrop/%s_1.png|0,0,656,1024?image/loading/backdrop/%s_2.png|0,0,1024,28?image/loading/backdrop/%s_3.png|0,0,656,28",
            img_name.c_str(), img_name.c_str(), img_name.c_str(), img_name.c_str());
    else
        img_file.format(L"image/loading/backdrop/%s_0.png?image/loading/backdrop/%s_1.png?image/loading/backdrop/%s_2.png?image/loading/backdrop/%s_3.png",
            img_name.c_str(), img_name.c_str(), img_name.c_str(), img_name.c_str());
    <ui_backcloth*>(ld->deep_find_child(L"xxv_backdrop"))->set_image(img_file);
    ui_string tip = xxv_text(L"xxv_msg_loading_tip");
    tip += name;
    <ui_label*>(ld->deep_find_child(L"xxv_load_tip"))->set_text(tip);
    xxv_progress(<void*>(0));
    ld->visible(true);
}

// 进度条：n = 0～100，宽度和游戏的 add_load_processing 一样从 100 长到 660
void xxv_progress(void* p)
{
    int n = <int>(p);
    if (n < 0) n = 0;
    if (n > 100) n = 100;
    ui_control* ld = xxv_child(L"xxv_loading");
    if (ld == NULL) return;
    ui_picture_frame* progress = <ui_picture_frame*>(ld->deep_find_child(L"xxv_progress"));
    if (progress == NULL) return;
    ui_point progress_size(<float>(100 + n * 56 / 10), 80.0f);
    progress->size(progress_size);
}

void xxv_hide_loading()
{
    ui_control* ld = xxv_child(L"xxv_loading");
    if (ld != NULL) ld->visible(false);
}

// 插件载入完成后调用：编号 >= 0 为成功，-1 为失败
void xxv_set_map(void* p)
{
    int idx = <int>(p);
    xxv_hide_loading();
    if (idx < 0)
    {
        xxv_set_title(xxv_text(L"xxv_msg_failed"));
        return;
    }
    xxv_current = idx;
    xxv_update_title();
    ui_control* list = xxv_child(L"xxv_list");
    if (list != NULL) list->visible(false);
    xxv_render();
}

void on_row(ui_control* c)
{
    int id = c->get_var().to_int();
    xxv_request = id + 1;
    xxv_loading(<void*>(id));
    xxv_set_title(xxv_text(L"xxv_msg_loading"));
}

void on_search(ui_control*)
{
    xxv_offset = 0;
    xxv_render();
}

void on_search_key(ui_control*, short key)
{
    if (key == VK_RETURN) on_search(NULL);
}

void on_prev(ui_control*)
{
    if (xxv_offset >= @@NROWS@@) xxv_offset -= @@NROWS@@;
    xxv_render();
}

void on_next(ui_control*)
{
    if (xxv_offset + @@NROWS@@ < xxv_total) xxv_offset += @@NROWS@@;
    xxv_render();
}

void on_toggle(ui_control*)
{
    xxv_toggle_list();
}


// ---------------- 添加角色（cha_pic 表） ----------------
// 显示名、搜索用的关键字（名字 + 目录名 + #编号）、分类分别放在 XML 的 xxc_d_* / xxc_k_* / xxc_c_* 里，
// 第一次打开时拆成数组缓存起来。点一行只记下编号，插件经 ui.c 的 XXV_PollChar 取走后自己建模型。

int xxc_offset = 0;
int xxc_total = 0;
int xxc_request = 0;
int xxc_cat = 0;
bool xxc_ready = false;
variant xxc_disp;
variant xxc_key;
variant xxc_cats;

void xxc_load()
{
    if (xxc_ready) return;
    ui_string d;
    ui_string k;
    ui_string c;
    for (int i = 0; i < @@CNDATA@@; ++i)
    {
        ui_string name;
        name.format(L"xxc_d_%d", i);
        d += xxv_text(name.c_str());
        name.format(L"xxc_k_%d", i);
        k += xxv_text(name.c_str());
        name.format(L"xxc_c_%d", i);
        c += xxv_text(name.c_str());
    }
    xxc_disp = variant(d).split_to_array(L'|');
    xxc_key = variant(k).split_to_array(L'|');
    xxc_cats = variant(c).split_to_array(L'|');
    xxc_ready = true;
}

void xxc_set_title(const ui_string& text)
{
    ui_label* title = <ui_label*>(xxv_child(L"xxc_title"));
    if (title != NULL) title->set_text(text);
}

void xxc_render()
{
    ui_control* list = xxv_child(L"xxc_list");
    if (list == NULL) return;
    xxc_load();
    ui_string cat_name;
    cat_name.format(L"xxc_cat_%d", xxc_cat);
    <ui_image_button*>(list->deep_find_child(L"xxc_catbtn"))->set_text(xxv_text(cat_name.c_str()));
    ui_string query = <ui_rich_box*>(list->deep_find_child(L"xxc_search"))->get_text();
    // 纯数字按编号精确匹配（关键字里编号写成 #编号#）
    if (!query.empty() && ui_string(query.to_int()) == query) query = ui_string(L"#") + query + ui_string(L"#");
    int count = 0;
    int shown = 0;
    for (int i = 0, n = xxc_disp.size(); i < n; ++i)
    {
        if (xxc_cat > 0 && xxc_cats.get(i).to_int() != xxc_cat) continue;
        if (!query.empty() && xxc_key.get(i).to_string().find(query) == -1) continue;
        if (count >= xxc_offset && shown < @@NROWS@@)
        {
            ui_string row_name;
            row_name.format(L"xxc_row_%d", shown);
            ui_image_button* row = <ui_image_button*>(list->deep_find_child(row_name));
            if (row != NULL)
            {
                row->set_text(xxc_disp.get(i).to_string());
                row->set_var(variant(i));
                row->visible(true);
            }
            ++shown;
        }
        ++count;
    }
    xxc_total = count;
    for (int k = shown; k < @@NROWS@@; ++k)
    {
        ui_string row_name;
        row_name.format(L"xxc_row_%d", k);
        ui_control* row = list->deep_find_child(row_name);
        if (row != NULL) row->visible(false);
    }
    ui_string page;
    if (count == 0)
    {
        page = xxv_text(L"xxc_msg_none");
    }
    else
    {
        ui_string part;
        page = xxv_text(L"xxv_msg_page");
        part.format(L"%d/%d (", xxc_offset / @@NROWS@@ + 1, (count + @@NROWS@@ - 1) / @@NROWS@@);
        page += part;
        page += xxv_text(L"xxv_msg_total");
        part.format(L"%d)", count);
        page += part;
    }
    <ui_label*>(list->deep_find_child(L"xxc_page"))->set_text(page);
}

void on_char_toggle(ui_control*)
{
    ui_control* list = xxv_child(L"xxc_list");
    if (list == NULL) return;
    if (list->visible())
    {
        list->visible(false);
        return;
    }
    xxv_hide_child(L"xxv_list");
    xxc_set_title(xxv_text(L"xxc_msg_title"));
    list->visible(true);
    xxc_render();
}

void on_char_row(ui_control* c)
{
    int id = c->get_var().to_int();
    xxc_request = id + 1;
}

void on_char_search(ui_control*)
{
    xxc_offset = 0;
    xxc_render();
}

void on_char_search_key(ui_control*, short key)
{
    if (key == VK_RETURN) on_char_search(NULL);
}

void on_char_cat(ui_control*)
{
    xxc_cat = (xxc_cat + 1) % 9;
    xxc_offset = 0;
    xxc_render();
}

void xxc_move(int pages)
{
    xxc_offset += pages * @@NROWS@@;
    if (xxc_offset + @@NROWS@@ > xxc_total) xxc_offset = (xxc_total - 1) / @@NROWS@@ * @@NROWS@@;
    if (xxc_offset < 0) xxc_offset = 0;
    xxc_render();
}

void on_char_prev(ui_control*) { xxc_move(-1); }
void on_char_next(ui_control*) { xxc_move(1); }
void on_char_prev10(ui_control*) { xxc_move(-10); }
void on_char_next10(ui_control*) { xxc_move(10); }

// 插件取走点选的角色：返回编号 + 1，0 表示没有
void* xxc_poll()
{
    int r = xxc_request;
    xxc_request = 0;
    return <void*>(r);
}

// 插件建好模型后调用：编号 >= 0 为成功，-1 为失败
void xxc_done(void* p)
{
    int idx = <int>(p);
    if (idx < 0)
    {
        xxc_set_title(xxv_text(L"xxc_msg_failed"));
        return;
    }
    xxc_load();
    ui_string text = xxv_text(L"xxc_msg_added");
    text += xxc_disp.get(idx).to_string();
    xxc_set_title(text);
}

// ---------- 点场景里的模型弹出的菜单 ----------
// 根控件只收到没被按钮、列表、菜单接走的点击，也就是点在场景上。
// 插件取走点击后用 GetRay 判断点中了哪个模型，点中了就调 xxm_show 弹菜单。

int xxm_click = 0;
int xxm_action = 0;
int xxm_slot = -1;
float xxm_x = 0.0f;
float xxm_y = 0.0f;
float xxm_mx = 0.0f;
float xxm_my = 0.0f;

void on_root_mouse(ui_control* c, int msg, const ui_point& pt)
{
    if (msg != uic_mouse_left_down) return;
    ui_point p = ui.cursor_pos();
    xxm_x = p.x;
    xxm_y = p.y;
    // 菜单开着时这一下只是收起菜单（2），不让插件拿去选模型、走路
    ui_control* m = xxv_child(L"xxm_menu");
    bool menu_open = m != NULL && m->visible();
    xxv_hide_child(L"xxm_menu");
    xxv_hide_child(L"xxa_menu");
    xxv_hide_child(L"xxr_menu");
    xxm_click = menu_open ? 2 : 1;
}

// 插件每 0.1 秒取一次：菜单动作 = 动作 * 65536 + 模型槽位；场景点击 = 1；没有 = 0
void* xxm_poll()
{
    int r = 0;
    if (xxm_action > 0) r = xxm_action * 65536 + xxm_slot;
    else if (xxm_click != 0) r = xxm_click;
    xxm_action = 0;
    xxm_click = 0;
    return <void*>(r);
}

// 插件点中模型后调用：参数 = 槽位 * 65536 + (角色表编号 + 1)；-1 收起菜单
void xxm_show(void* p)
{
    int v = <int>(p);
    ui_control* m = xxv_child(L"xxm_menu");
    if (m == NULL) return;
    if (v < 0)
    {
        m->visible(false);
        return;
    }
    xxm_slot = v / 65536;
    int cha = v % 65536 - 1;
    ui_string title;
    if (cha >= 0)
    {
        xxc_load();
        title = xxc_disp.get(cha).to_string();
    }
    else title = xxv_text(L"xxm_msg_model");
    ui_label* lb = <ui_label*>(m->deep_find_child(L"xxm_title"));
    if (lb != NULL) lb->set_text(title);

    // 摆到鼠标右下方，超出屏幕就往回挪
    float x = xxm_x + 4.0f;
    float y = xxm_y + 4.0f;
    ui_point sc = ui.screen_size();
    if (x + 210.0f > sc.x) x = sc.x - 210.0f;
    if (y + 232.0f > sc.y) y = sc.y - 232.0f;
    if (x < 0.0f) x = 0.0f;
    if (y < 0.0f) y = 0.0f;
    m->set_margin(ui_rect(x, y, 0.0f, 0.0f));
    xxm_mx = x;
    xxm_my = y;
    xxv_hide_child(L"xxa_menu");
    xxv_hide_child(L"xxr_menu");
    m->visible(true);
}

// ---------- 二级菜单：动画 ----------
// 插件只能传整数，动画名按字母表下标编码：每个字符 6 位，一个整数 5 个字符（63 = 空）。
// xxa_put：>= 0 追加字符；-1 一个名字结束；-2 清空；-3 显示

ui_string xxa_buf;
ui_string xxa_cur;
variant xxa_names;
int xxa_count = 0;
int xxa_offset = 0;

void xxa_set_title(const ui_string& text)
{
    ui_label* lb = <ui_label*>(xxv_child(L"xxa_title"));
    if (lb != NULL) lb->set_text(text);
}

void xxa_render()
{
    ui_control* m = xxv_child(L"xxa_menu");
    if (m == NULL) return;
    for (int i = 0; i < 10; ++i)
    {
        ui_string row_name;
        row_name.format(L"xxa_row_%d", i);
        ui_image_button* row = <ui_image_button*>(m->deep_find_child(row_name.c_str()));
        if (row == NULL) continue;
        int k = xxa_offset + i;
        if (k >= xxa_count)
        {
            row->visible(false);
            continue;
        }
        ui_string name = xxa_names.get(k).to_string();
        // 名字开头的字母部分查中文提示（gj01 → 攻击）
        int n = 0;
        ui_string digits = L"0123456789";
        while (n < name.length() && digits.find(name.substr(n, 1)) == -1) ++n;
        // 先按完整动作名查（spr_list 的注释），没有再按开头的字母部分查（gj01 → 攻击）
        ui_string full_name = ui_string(L"xxa_n_") + name;
        ui_string text = name;
        ui_string hint = xxv_text(full_name.c_str());
        if (hint.empty())
        {
            ui_string hint_name = ui_string(L"xxa_h_") + name.substr(0, n);
            hint = xxv_text(hint_name.c_str());
        }
        if (!hint.empty()) text += ui_string(L"  ") + hint;
        row->set_text(text);
        row->set_var(variant(k));
        row->visible(true);
    }
    ui_string title = xxv_text(L"xxa_msg_title");
    if (xxa_count == 0) title = xxv_text(L"xxa_msg_none");
    else
    {
        ui_string page;
        page.format(L"%d/%d", xxa_offset / 10 + 1, (xxa_count + 9) / 10);
        title += page;
    }
    xxa_set_title(title);
}

// 点了“动画”：先把二级菜单摆在菜单旁边，显示“正在读取”，等插件把名字送来
void xxa_open()
{
    ui_control* m = xxv_child(L"xxa_menu");
    if (m == NULL) return;
    float x = xxm_mx + 214.0f;
    ui_point sc = ui.screen_size();
    if (x + 280.0f > sc.x) x = xxm_mx - 284.0f;
    if (x < 0.0f) x = 0.0f;
    float y = xxm_my;
    if (y + 452.0f > sc.y) y = sc.y - 452.0f;
    if (y < 0.0f) y = 0.0f;
    m->set_margin(ui_rect(x, y, 0.0f, 0.0f));
    xxa_count = 0;
    xxa_offset = 0;
    xxa_render();
    xxa_set_title(xxv_text(L"xxa_msg_loading"));
    m->visible(true);
}

void xxa_put(void* p)
{
    int v = <int>(p);
    if (v == -2)
    {
        xxa_buf = L"";
        xxa_cur = L"";
        xxa_count = 0;
        return;
    }
    if (v == -1)
    {
        if (!xxa_buf.empty()) xxa_buf += L"|";
        xxa_buf += xxa_cur;
        xxa_cur = L"";
        xxa_count += 1;
        return;
    }
    if (v == -3)
    {
        xxa_names = variant(xxa_buf).split_to_array(L'|');
        xxa_offset = 0;
        xxa_render();
        return;
    }
    ui_string alpha = L"abcdefghijklmnopqrstuvwxyz0123456789_?";
    for (int i = 0; i < 5; ++i)
    {
        int c = v % 64;
        v = v / 64;
        if (c < 38) xxa_cur += alpha.substr(c, 1);
    }
}

void on_anim_row(ui_control* c)
{
    xxm_action = 100 + c->get_var().to_int();
}

void on_anim_stop(ui_control*)
{
    xxm_action = 8;
}

void on_anim_prev(ui_control*)
{
    if (xxa_offset >= 10) xxa_offset -= 10;
    xxa_render();
}

void on_anim_next(ui_control*)
{
    if (xxa_offset + 10 < xxa_count) xxa_offset += 10;
    xxa_render();
}

// 二级菜单：调整。点了不收起，方便连着点
void xxr_open()
{
    ui_control* m = xxv_child(L"xxr_menu");
    if (m == NULL) return;
    float x = xxm_mx + 214.0f;
    ui_point sc = ui.screen_size();
    if (x + 210.0f > sc.x) x = xxm_mx - 214.0f;
    if (x < 0.0f) x = 0.0f;
    float y = xxm_my;
    if (y + 202.0f > sc.y) y = sc.y - 202.0f;
    if (y < 0.0f) y = 0.0f;
    m->set_margin(ui_rect(x, y, 0.0f, 0.0f));
    xxv_hide_child(L"xxa_menu");
    m->visible(true);
}

void on_rot_menu(ui_control* c)
{
    xxm_action = c->name().substr(4, 1).to_int();
}

// 菜单按钮 xxm_1、xxm_6、xxm_7 交给插件执行；xxm_9 展开调整；xxm_0 是关闭。删除后菜单收起
void on_menu(ui_control* c)
{
    int a = c->name().substr(4, 1).to_int();
    if (a == 0 || a == 1)
    {
        xxv_hide_child(L"xxm_menu");
        xxv_hide_child(L"xxa_menu");
        xxv_hide_child(L"xxr_menu");
    }
    if (a == 9)
    {
        xxr_open();
        return;
    }
    if (a == 7)
    {
        xxv_hide_child(L"xxr_menu");
        xxa_open();
    }
    if (a > 0) xxm_action = a;
}

// ---------- 选中模型头顶的“当前选中” ----------
// 插件每帧传头顶在窗口里的相对位置：x * 65536 + y（各 0～32767）；-1 隐藏
int xxs_last = -2;

void xxs_head(void* p)
{
    int v = <int>(p);
    if (v == xxs_last) return;
    xxs_last = v;
    ui_control* h = xxv_child(L"xxs_head");
    if (h == NULL) return;
    if (v < 0)
    {
        h->visible(false);
        return;
    }
    // 插件传的是窗口里的相对位置（0～32767），按界面尺寸换算
    ui_point sc = ui.screen_size();
    float x = <float>(v / 65536) * sc.x / 32768.0f - 80.0f;
    float y = <float>(v % 65536) * sc.y / 32768.0f - 26.0f;
    h->set_margin(ui_rect(x, y, 0.0f, 0.0f));
    h->visible(true);
}
