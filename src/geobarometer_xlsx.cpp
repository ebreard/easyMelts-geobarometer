/*
 easyMelts geobarometer: Excel workbook of a geobarometer run.
 Copyright (c) 2026 Eric C. P. Breard.
 Part of easyMelts, distributed under the GNU General Public License version 3 (see LICENSE.txt).

 The workbook is written from the summary and detail CSV files, so it can be made for any run of the
 window or the command-line tool, including the files of earlier releases. It has three sheets:
 Viewer (a run number in B1, stepped with the -1/+1 arrows of a spin button next to it or typed; the
 run's results and two native Excel charts follow it), Summary (one row per run, with its flags,
 filterable) and Detail (one row per run and pressure).

 Runs are numbered in the order the Viewer steps through them: by default every analysis at the
 first fO2 offset in the order of the input file, then every analysis at the next offset, and so on
 (MELTS_Excel's temp sheet steps through its rows the same way). Summary and Detail list the runs in
 that order, with the number in their first column. The spin button is a form control (no macro):
 libxlsxwriter has none, so it is added to the finished file (AddSpinButton).
*/

#include "geobarometer.hpp"
extern "C" {
#include "xlsxwriter.h"
}

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <numeric>
#include <set>
#include <string>
#include <vector>

namespace {

// CSV as the geobarometer writes it: commas, fields with a comma, quote or line break in quotes.
bool ReadTable(const std::string &path, std::vector<std::string> &head, std::vector<std::vector<std::string>> &rows) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::vector<std::string>> all;
    std::vector<std::string> row;
    std::string field;
    bool quoted = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (quoted) {
            if (c == '"') {
                if (i + 1 < text.size() && text[i + 1] == '"') {
                    field += '"';
                    ++i;
                } else
                    quoted = false;
            } else
                field += c;
        } else if (c == '"')
            quoted = true;
        else if (c == ',') {
            row.push_back(field);
            field.clear();
        } else if (c == '\n' || c == '\r') {
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
            row.push_back(field);
            field.clear();
            if (!(row.size() == 1 && row[0].empty())) all.push_back(row);
            row.clear();
        } else
            field += c;
    }
    if (!field.empty() || !row.empty()) {
        row.push_back(field);
        all.push_back(row);
    }
    if (all.empty()) return false;
    head = all[0];
    if (!head.empty() && head[0].size() >= 3 && (unsigned char)head[0][0] == 0xEF) head[0] = head[0].substr(3); // BOM
    rows.assign(all.begin() + 1, all.end());
    for (auto &r : rows) r.resize(head.size());
    return true;
}

bool Number(const std::string &s, double &v) {
    if (s.empty()) return false;
    char *end = nullptr;
    v = std::strtod(s.c_str(), &end);
    return end && *end == '\0';
}

std::string Col(int c) { // 0 -> A
    std::string s;
    for (++c; c > 0; c = (c - 1) / 26) s.insert(s.begin(), char('A' + (c - 1) % 26));
    return s;
}

int Find(const std::vector<std::string> &head, const std::string &name) {
    auto it = std::find(head.begin(), head.end(), name);
    return it == head.end() ? -1 : (int)(it - head.begin());
}

void WriteCell(lxw_worksheet *ws, int r, int c, const std::string &v, lxw_format *num) {
    double x;
    if (Number(v, x)) worksheet_write_number(ws, r, c, x, num);
    else if (!v.empty()) worksheet_write_string(ws, r, c, v.c_str(), nullptr);
}

lxw_chart_line Line(lxw_color_t color, float width, uint8_t dash = LXW_CHART_LINE_DASH_SOLID) {
    lxw_chart_line l = {};
    l.color = color;
    l.width = width;
    l.dash_type = dash;
    return l;
}


// ---- the spin button, added to the finished workbook ----
// An .xlsx file is a zip archive. Its parts are read back, the Viewer sheet (sheet1) gets a form
// control written the way Excel writes one (a VML shape for older readers, a controls element and a
// ctrlProp part for Excel 2010 and later), and the archive is written again. Parts that do not change
// are copied as they are (still compressed); the changed and new ones are stored.

struct ZipPart {
    std::string name, data; // data: as stored in the archive (compressed if method is 8)
    uint16_t method = 0, time = 0, date = 0;
    uint32_t crc = 0, usize = 0;
};

uint32_t Get32(const std::string &b, size_t i) {
    return (uint32_t)(unsigned char)b[i] | (uint32_t)(unsigned char)b[i + 1] << 8 | (uint32_t)(unsigned char)b[i + 2] << 16 |
           (uint32_t)(unsigned char)b[i + 3] << 24;
}
uint16_t Get16(const std::string &b, size_t i) { return (uint16_t)((unsigned char)b[i] | (unsigned char)b[i + 1] << 8); }
void Put32(std::string &b, uint32_t v) {
    for (int k = 0; k < 4; ++k) b += char((v >> (8 * k)) & 0xFF);
}
void Put16(std::string &b, uint16_t v) {
    b += char(v & 0xFF);
    b += char(v >> 8);
}

bool ReadZip(const std::string &path, std::vector<ZipPart> &parts) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    const std::string b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (b.size() < 22) return false;
    size_t e = b.size() - 22;
    while (Get32(b, e) != 0x06054b50) {
        if (e == 0 || b.size() - e > 22 + 65535) return false;
        --e;
    }
    const uint16_t n = Get16(b, e + 10);
    size_t c = Get32(b, e + 16);
    for (uint16_t k = 0; k < n; ++k) {
        if (c + 46 > b.size() || Get32(b, c) != 0x02014b50) return false;
        ZipPart p;
        p.method = Get16(b, c + 10);
        p.time = Get16(b, c + 12);
        p.date = Get16(b, c + 14);
        p.crc = Get32(b, c + 16);
        const uint32_t csize = Get32(b, c + 20);
        p.usize = Get32(b, c + 24);
        const uint16_t nl = Get16(b, c + 28), xl = Get16(b, c + 30), cl = Get16(b, c + 32);
        const size_t local = Get32(b, c + 42);
        if (csize == 0xFFFFFFFF || p.usize == 0xFFFFFFFF || local + 30 > b.size() || (p.method != 0 && p.method != 8)) return false;
        p.name = b.substr(c + 46, nl);
        const size_t data = local + 30 + Get16(b, local + 26) + Get16(b, local + 28);
        if (data + csize > b.size()) return false;
        p.data = b.substr(data, csize);
        parts.push_back(p);
        c += 46 + nl + xl + cl;
    }
    return true;
}

bool Inflate(const ZipPart &p, std::string &out) {
    if (p.method == 0) {
        out = p.data;
        return true;
    }
    out.assign(p.usize, '\0');
    z_stream z = {};
    if (inflateInit2(&z, -MAX_WBITS) != Z_OK) return false;
    z.next_in = (Bytef *)p.data.data();
    z.avail_in = (uInt)p.data.size();
    z.next_out = (Bytef *)&out[0];
    z.avail_out = (uInt)out.size();
    const int r = inflate(&z, Z_FINISH);
    inflateEnd(&z);
    return r == Z_STREAM_END && z.total_out == out.size();
}

void Store(ZipPart &p, const std::string &text) {
    p.method = 0;
    p.data = text;
    p.usize = (uint32_t)text.size();
    p.crc = (uint32_t)crc32(0L, (const Bytef *)text.data(), (uInt)text.size());
}

bool WriteZip(const std::string &path, const std::vector<ZipPart> &parts) {
    std::string out, dir;
    for (const auto &p : parts) {
        const uint32_t offset = (uint32_t)out.size();
        for (std::string *h : {&out, &dir}) {
            const bool central = h == &dir;
            Put32(*h, central ? 0x02014b50 : 0x04034b50);
            if (central) Put16(*h, 20);
            Put16(*h, 20);
            Put16(*h, 0);
            Put16(*h, p.method);
            Put16(*h, p.time);
            Put16(*h, p.date);
            Put32(*h, p.crc);
            Put32(*h, (uint32_t)p.data.size());
            Put32(*h, p.usize);
            Put16(*h, (uint16_t)p.name.size());
            Put16(*h, 0);
            if (central) {
                Put16(*h, 0);
                Put16(*h, 0);
                Put16(*h, 0);
                Put32(*h, 0);
                Put32(*h, offset);
            }
            *h += p.name;
        }
        out += p.data;
    }
    const uint32_t at = (uint32_t)out.size();
    out += dir;
    Put32(out, 0x06054b50);
    Put32(out, 0);
    Put16(out, (uint16_t)parts.size());
    Put16(out, (uint16_t)parts.size());
    Put32(out, (uint32_t)dir.size());
    Put32(out, at);
    Put16(out, 0);
    const std::string tmp = path + ".tmp";
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        if (!o || !o.write(out.data(), (std::streamsize)out.size())) return false;
    }
    std::remove(path.c_str());
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

// Spin button on sheet1 filling cell (col1, row1) (0-based), linked to `cell` (e.g. $B$1), stepping by
// 1 between lo and hi. Wider than tall, so Excel draws it with left (-1) and right (+1) arrows; the
// cell is w_px by h_px pixels and lies left_px and top_px from the sheet's top left corner.
bool AddSpinButton(const std::string &xlsx, const std::string &cell, int lo, int hi, int col1, int row1, int w_px, int h_px,
                   int left_px, int top_px) {
    std::vector<ZipPart> parts;
    if (!ReadZip(xlsx, parts)) return false;
    auto part = [&](const std::string &name) -> ZipPart * {
        for (auto &p : parts)
            if (p.name == name) return &p;
        return nullptr;
    };
    ZipPart *sheet = part("xl/worksheets/sheet1.xml"), *rels = part("xl/worksheets/_rels/sheet1.xml.rels"),
            *types = part("[Content_Types].xml");
    if (!sheet || !rels || !types || part("xl/drawings/vmlDrawing1.vml") || part("xl/ctrlProps/ctrlProp1.xml")) return false;
    std::string s, r, t;
    if (!Inflate(*sheet, s) || !Inflate(*rels, r) || !Inflate(*types, t)) return false;

    int next = 1;
    while (r.find("Id=\"rId" + std::to_string(next) + "\"") != std::string::npos) ++next;
    const std::string vml_id = "rId" + std::to_string(next), ctrl_id = "rId" + std::to_string(next + 1);
    const size_t rend = r.rfind("</Relationships>");
    if (rend == std::string::npos) return false;
    r.insert(rend, "<Relationship Id=\"" + vml_id +
                       "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/vmlDrawing\" "
                       "Target=\"../drawings/vmlDrawing1.vml\"/><Relationship Id=\"" + ctrl_id +
                       "\" Type=\"http://schemas.microsoft.com/office/2007/relationships/ctrlProp\" Target=\"../ctrlProps/ctrlProp1.xml\"/>");

    const size_t tend = t.rfind("</Types>");
    if (tend == std::string::npos) return false;
    std::string add;
    if (t.find("Extension=\"vml\"") == std::string::npos)
        add += "<Default Extension=\"vml\" ContentType=\"application/vnd.openxmlformats-officedocument.vmlDrawing\"/>";
    add += "<Override PartName=\"/xl/ctrlProps/ctrlProp1.xml\" ContentType=\"application/vnd.ms-excel.controlproperties+xml\"/>";
    t.insert(tend, add);

    // the sheet: namespaces on its root, then legacyDrawing and controls right after its drawing
    const size_t root = s.find("<worksheet ");
    const size_t drawing = s.find("<drawing ");
    const size_t after = drawing == std::string::npos ? std::string::npos : s.find("/>", drawing);
    if (root == std::string::npos || after == std::string::npos) return false;
    const int px = 9525; // EMU per pixel
    auto xy = [&](const char *tag, int col, int colpx, int row, int rowpx) {
        return std::string("<") + tag + "><xdr:col>" + std::to_string(col) + "</xdr:col><xdr:colOff>" + std::to_string(colpx * px) +
               "</xdr:colOff><xdr:row>" + std::to_string(row) + "</xdr:row><xdr:rowOff>" + std::to_string(rowpx * px) +
               "</xdr:rowOff></" + tag + ">";
    };
    const std::string controls =
        "<legacyDrawing r:id=\"" + vml_id + "\"/>"
        "<mc:AlternateContent><mc:Choice Requires=\"x14\"><controls><mc:AlternateContent><mc:Choice Requires=\"x14\">"
        "<control shapeId=\"1025\" r:id=\"" + ctrl_id + "\" name=\"Spinner 1\"><controlPr defaultSize=\"0\" autoPict=\"0\" "
        "altText=\"Step to the previous or next run\"><anchor moveWithCells=\"1\">" +
        xy("from", col1, 0, row1, 0) + xy("to", col1 + 1, 0, row1 + 1, 0) +
        "</anchor></controlPr></control></mc:Choice></mc:AlternateContent></controls></mc:Choice></mc:AlternateContent>";
    s.insert(after + 2, controls);
    s.insert(root + 11, "xmlns:mc=\"http://schemas.openxmlformats.org/markup-compatibility/2006\" "
                        "xmlns:x14=\"http://schemas.microsoft.com/office/spreadsheetml/2009/9/main\" "
                        "xmlns:xdr=\"http://schemas.openxmlformats.org/drawingml/2006/spreadsheetDrawing\" ");

    const std::string lo_s = std::to_string(lo), hi_s = std::to_string(hi);
    const std::string ctrl =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n"
        "<formControlPr xmlns=\"http://schemas.microsoft.com/office/spreadsheetml/2009/9/main\" objectType=\"Spin\" dx=\"16\" "
        "fmlaLink=\"" + cell + "\" max=\"" + hi_s + "\" min=\"" + lo_s + "\" page=\"10\" val=\"" + lo_s + "\"/>";
    // VML anchor: left column, its offset (px), top row, offset, right column, offset, bottom row, offset
    const std::string anchor = std::to_string(col1) + ", 0, " + std::to_string(row1) + ", 0, " + std::to_string(col1 + 1) +
                               ", 0, " + std::to_string(row1 + 1) + ", 0";
    const std::string vml =
        "<xml xmlns:v=\"urn:schemas-microsoft-com:vml\" xmlns:o=\"urn:schemas-microsoft-com:office:office\" "
        "xmlns:x=\"urn:schemas-microsoft-com:office:excel\">\r\n"
        " <o:shapelayout v:ext=\"edit\"><o:idmap v:ext=\"edit\" data=\"1\"/></o:shapelayout>"
        "<v:shapetype id=\"_x0000_t201\" coordsize=\"21600,21600\" o:spt=\"201\" path=\"m,l,21600r21600,l21600,xe\">"
        "<v:stroke joinstyle=\"miter\"/><v:path shadowok=\"f\" o:extrusionok=\"f\" strokeok=\"f\" fillok=\"f\" o:connecttype=\"rect\"/>"
        "<o:lock v:ext=\"edit\" shapetype=\"t\"/></v:shapetype>"
        "<v:shape id=\"_x0000_s1025\" type=\"#_x0000_t201\" style=\"position:absolute;margin-left:" + std::to_string(left_px * 3 / 4) + "pt;margin-top:" +
        std::to_string(top_px * 3 / 4) + "pt;width:" + std::to_string(w_px * 3 / 4) +
        "pt;height:" + std::to_string(h_px * 3 / 4) + "pt;z-index:1\" filled=\"f\" fillcolor=\"window [65]\" stroked=\"f\" "
        "strokecolor=\"windowText [64]\" o:insetmode=\"auto\"><o:lock v:ext=\"edit\" rotation=\"t\" text=\"t\"/>"
        "<v:textbox style=\"mso-direction-alt:auto\" o:singleclick=\"f\"/><x:ClientData ObjectType=\"Spin\">"
        "<x:MoveWithCells/><x:Anchor>" + anchor + "</x:Anchor><x:PrintObject>False</x:PrintObject><x:AutoFill>False</x:AutoFill>"
        "<x:Val>" + lo_s + "</x:Val><x:Min>" + lo_s + "</x:Min><x:Max>" + hi_s + "</x:Max><x:Inc>1</x:Inc><x:Page>10</x:Page>"
        "<x:FmlaLink>" + cell + "</x:FmlaLink></x:ClientData></v:shape></xml>";

    Store(*sheet, s);
    Store(*rels, r);
    Store(*types, t);
    ZipPart v, c;
    v.name = "xl/drawings/vmlDrawing1.vml";
    c.name = "xl/ctrlProps/ctrlProp1.xml";
    v.time = c.time = sheet->time;
    v.date = c.date = sheet->date;
    Store(v, vml);
    Store(c, ctrl);
    parts.push_back(v);
    parts.push_back(c);
    return WriteZip(xlsx, parts);
}

} // namespace

namespace Geobarometer {

bool WriteWorkbook(const std::string &summary_csv, const std::string &detail_csv, const std::string &xlsx, std::string &error,
                   bool by_fo2) {
    std::vector<std::string> sh, dh;
    std::vector<std::vector<std::string>> srows, drows;
    if (!ReadTable(summary_csv, sh, srows)) {
        error = "cannot read " + summary_csv;
        return false;
    }
    if (!ReadTable(detail_csv, dh, drows)) {
        error = "cannot read " + detail_csv;
        return false;
    }
    const int s_sample = Find(sh, "sample"), s_off = Find(sh, "fO2_offset");
    const int d_sample = Find(dh, "sample"), d_off = Find(dh, "fO2_offset"), d_p = Find(dh, "P_MPa");
    const int d_liq = Find(dh, "wet_liquidus_C"), d_d3 = Find(dh, "delta_3"), d_d2 = Find(dh, "delta_2");
    if (s_sample < 0 || s_off < 0 || d_sample < 0 || d_off < 0 || d_p < 0 || d_liq < 0 || d_d3 < 0 || d_d2 < 0 ||
        d_liq + 3 >= (int)dh.size() || srows.empty()) {
        error = "not a geobarometer summary and detail pair";
        return false;
    }

    // One label per run (sample and offset), in the order of the summary; repeats get #2, #3...
    std::vector<std::string> labels;
    std::map<std::string, int> seen;
    for (const auto &r : srows) {
        std::string base = r[s_sample] + " (" + (r[s_off].size() && r[s_off][0] == '-' ? "" : "+") + r[s_off] + ")";
        const int k = ++seen[base];
        labels.push_back(k == 1 ? base : base + " #" + std::to_string(k));
    }
    std::vector<std::string> dlabels(drows.size());
    {
        std::map<std::string, int> occurrence;
        std::string prev;
        for (size_t i = 0; i < drows.size(); ++i) {
            const std::string key = drows[i][d_sample] + "\x1f" + drows[i][d_off];
            if (key != prev) ++occurrence[key];
            prev = key;
            const std::string base = drows[i][d_sample] + " (" + (drows[i][d_off].size() && drows[i][d_off][0] == '-' ? "" : "+") + drows[i][d_off] + ")";
            dlabels[i] = occurrence[key] == 1 ? base : base + " #" + std::to_string(occurrence[key]);
        }
    }

    // Analysis: the composition (row of the input file) a run belongs to. Its runs are consecutive,
    // one per fO2 offset, so a new one starts with a new sample name or with an offset seen again.
    const int n_runs = (int)srows.size();
    std::vector<int> analysis(n_runs);
    {
        int n = 0;
        std::set<std::string> offsets;
        for (int i = 0; i < n_runs; ++i) {
            if (i == 0 || srows[i][s_sample] != srows[i - 1][s_sample] || offsets.count(srows[i][s_off])) {
                ++n;
                offsets.clear();
            }
            offsets.insert(srows[i][s_off]);
            analysis[i] = n;
        }
    }
    // Order of the runs (Viewer, Summary and Detail): every analysis at the first offset of the file
    // in input order, then at the next offset...; or, without by_fo2, the order of the file.
    std::vector<int> order(n_runs);
    std::iota(order.begin(), order.end(), 0);
    if (by_fo2) {
        std::map<double, int> group;
        auto key = [&](int i) {
            double v = 0.0;
            Number(srows[i][s_off], v);
            return v;
        };
        for (int i = 0; i < n_runs; ++i) group.emplace(key(i), (int)group.size());
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return group[key(a)] < group[key(b)]; });
    }
    std::vector<int> number(n_runs); // run number, from 1, in that order
    for (int k = 0; k < n_runs; ++k) number[order[k]] = k + 1;
    std::map<std::string, int> run_of_label;
    for (int i = 0; i < n_runs; ++i) run_of_label[labels[i]] = i;
    std::vector<int> drun(drows.size(), -1); // summary row of each detail row
    for (size_t i = 0; i < drows.size(); ++i) {
        auto it = run_of_label.find(dlabels[i]);
        if (it != run_of_label.end()) drun[i] = it->second;
    }
    std::vector<int> dorder(drows.size()); // detail rows by run number, pressures kept in their order
    std::iota(dorder.begin(), dorder.end(), 0);
    std::stable_sort(dorder.begin(), dorder.end(), [&](int a, int b) {
        const int na = drun[a] < 0 ? n_runs + 1 : number[drun[a]], nb = drun[b] < 0 ? n_runs + 1 : number[drun[b]];
        return na < nb;
    });
    // fixed axis ranges from all runs (Excel cannot follow the chosen run): pressures, and the temperatures
    double pmin = 1e300, pmax = -1e300, tmin = 1e300, tmax = -1e300;
    for (const auto &r : drows) {
        double v;
        if (Number(r[d_p], v)) pmin = std::min(pmin, v), pmax = std::max(pmax, v);
        for (int c = d_liq; c <= d_liq + 3; ++c)
            if (Number(r[c], v)) tmin = std::min(tmin, v), tmax = std::max(tmax, v);
    }
    int max_rows = 1; // pressures per run
    {
        std::map<std::string, int> count;
        for (const auto &l : dlabels) max_rows = std::max(max_rows, ++count[l]);
    }

    lxw_workbook *wb = workbook_new(xlsx.c_str());
    if (!wb) {
        error = "cannot create " + xlsx;
        return false;
    }
    lxw_worksheet *view = workbook_add_worksheet(wb, "Viewer");
    lxw_worksheet *sum = workbook_add_worksheet(wb, "Summary");
    lxw_worksheet *det = workbook_add_worksheet(wb, "Detail");
    lxw_format *head = workbook_add_format(wb);
    format_set_bold(head);
    format_set_bg_color(head, 0xE8EEF4);
    format_set_bottom(head, LXW_BORDER_THIN);
    lxw_format *bold = workbook_add_format(wb);
    format_set_bold(bold);
    lxw_format *note = workbook_add_format(wb);
    format_set_italic(note);
    format_set_font_color(note, 0x52514E);
    lxw_format *grey = workbook_add_format(wb);
    format_set_font_color(grey, 0x8A8A8A);
    lxw_format *wrap = workbook_add_format(wb);
    format_set_text_wrap(wrap);
    lxw_format *num = nullptr;

    // Summary and Detail: the CSV tables in run order, with the run number, label and analysis in front
    const int lead = 3; // columns before those of the CSV file
    auto table = [&](lxw_worksheet *ws, const std::vector<std::string> &h, const std::vector<std::vector<std::string>> &rows,
                     const std::vector<int> &rows_order, const std::vector<int> &run) {
        worksheet_write_string(ws, 0, 0, "no.", head);
        worksheet_write_string(ws, 0, 1, "run", head);
        worksheet_write_string(ws, 0, 2, "analysis", head);
        for (size_t c = 0; c < h.size(); ++c) worksheet_write_string(ws, 0, (lxw_col_t)(c + lead), h[c].c_str(), head);
        for (size_t k = 0; k < rows_order.size(); ++k) {
            const int i = rows_order[k], g = run[i];
            const lxw_row_t r = (lxw_row_t)(k + 1);
            if (g >= 0) {
                worksheet_write_number(ws, r, 0, number[g], nullptr);
                worksheet_write_string(ws, r, 1, labels[g].c_str(), nullptr);
                worksheet_write_number(ws, r, 2, analysis[g], nullptr);
            }
            for (size_t c = 0; c < h.size(); ++c) WriteCell(ws, (int)r, (int)c + lead, rows[i][c], num);
        }
        worksheet_freeze_panes(ws, 1, 2);
        worksheet_autofilter(ws, 0, 0, (lxw_row_t)rows.size(), (lxw_col_t)(h.size() + lead - 1));
        worksheet_set_column(ws, 0, 0, 6, nullptr);
        worksheet_set_column(ws, 1, 1, 34, nullptr);
        worksheet_set_column(ws, 2, 2, 9, nullptr);
        worksheet_set_column(ws, lead, (lxw_col_t)(h.size() + lead - 1), 12, nullptr);
    };
    std::vector<int> self(n_runs);
    std::iota(self.begin(), self.end(), 0);
    table(sum, sh, srows, order, self);
    table(det, dh, drows, dorder, drun);

    // Viewer: the run number in B1 (spin button at its right, or typed), its results, and the values
    // the charts draw
    lxw_format *pick = workbook_add_format(wb);
    format_set_bold(pick);
    format_set_font_size(pick, 18);
    format_set_align(pick, LXW_ALIGN_CENTER);
    format_set_align(pick, LXW_ALIGN_VERTICAL_CENTER);
    format_set_bg_color(pick, 0xFFF2CC);
    format_set_border(pick, LXW_BORDER_THIN);
    lxw_format *title = workbook_add_format(wb);
    format_set_bold(title);
    format_set_font_size(title, 13);
    format_set_align(title, LXW_ALIGN_VERTICAL_CENTER);
    lxw_format *label = workbook_add_format(wb);
    format_set_bold(label);
    format_set_align(label, LXW_ALIGN_VERTICAL_CENTER);
    worksheet_set_row(view, 0, 40, nullptr); // tall, for the -1 / +1 arrows in C1
    worksheet_write_string(view, 0, 0, "Run no.", label);
    worksheet_write_number(view, 0, 1, 1, pick);
    lxw_data_validation dv = {};
    dv.validate = LXW_VALIDATION_TYPE_INTEGER;
    dv.criteria = LXW_VALIDATION_CRITERIA_BETWEEN;
    dv.minimum_number = 1;
    dv.maximum_number = n_runs;
    dv.error_title = (char *)"Run number";
    const std::string dv_message = "Type a run number from 1 to " + std::to_string(n_runs) + " (the no. column of Summary).";
    dv.error_message = (char *)dv_message.c_str();
    worksheet_data_validation_cell(view, 0, 1, &dv);
    const std::string of_n = std::to_string(n_runs);
    worksheet_write_formula(view, 0, 3,
                            ("=IFERROR(INDEX(Summary!$B:$B,$B$3)&\"   (\"&$B$1&\" of " + of_n + ", analysis \"&INDEX(Summary!$C:$C,$B$3)&\")\","
                             "\"type a run number from 1 to " + of_n + " in B1\")").c_str(),
                            title);
    worksheet_write_string(view, 1, 0,
                           (std::string("Step through the runs with the -1 / +1 arrows next to B1, or type a run number in B1. ") +
                            (by_fo2 ? "Runs go through every analysis at one fO2 offset, in the order of the input file, then the next offset. "
                                    : "Runs follow the order of the input file. ") +
                            "Their results and the two charts follow. Summary lists every run with its number and flags (filter a "
                            "column with its header arrow); Detail has every pressure.").c_str(),
                           note);
    worksheet_write_string(view, 2, 0, "summary row", grey);
    worksheet_write_formula(view, 2, 1, "=MATCH($B$1,Summary!$A:$A,0)", grey);
    worksheet_write_string(view, 2, 2, "detail row", grey);
    worksheet_write_formula(view, 2, 3, "=MATCH($B$1,Detail!$A:$A,0)", grey);

    auto scol = [&](const std::string &name) { const int i = Find(sh, name); return i < 0 ? std::string() : Col(i + lead); };
    auto sval = [&](const std::string &name) { // value of a summary column for the chosen run, "" if blank
        const std::string c = scol(name);
        if (c.empty()) return std::string("\"\"");
        const std::string ix = "INDEX(Summary!$" + c + ":$" + c + ",$B$3)";
        return "IF(" + ix + "=\"\",\"\"," + ix + ")";
    };
    const std::pair<const char *, std::string> fields[] = {
        {"sample", "sample"}, {"fO2 offset", "fO2_offset"}, {"P3 (MPa)", "P_3phase_MPa"}, {"min dT3 (C)", "min_dT_3phase_C"},
        {"flags, P3", "flags_3phase"}, {"P2 (MPa)", "P_2phase_MPa"}, {"min dT2 (C)", "min_dT_2phase_C"},
        {"two-phase pair", "phases_2phase"}, {"flags, P2", "flags_2phase"}, {"two-phase rule", "two_phase_rule"},
        {"threshold (C)", "threshold_C"}, {"notes", "notes"}};
    int row = 4;
    for (const auto &f : fields) {
        worksheet_write_string(view, row, 0, f.first, bold);
        worksheet_write_formula(view, row, 1, ("=" + sval(f.second)).c_str(), wrap);
        ++row;
    }
    worksheet_write_string(view, row, 0, "phases", bold);
    worksheet_write_formula(view, row, 1, ("=" + sval("phase1") + "&\", \"&" + sval("phase2") + "&\", \"&" + sval("phase3")).c_str(), nullptr);
    worksheet_set_column(view, 0, 0, 16, nullptr);
    worksheet_set_column(view, 1, 1, 46, nullptr);
    worksheet_set_column(view, 2, 2, 16, nullptr); // C: the -1 / +1 arrows
    worksheet_set_column(view, 3, 12, 9, nullptr);

    // values of the chosen run at each pressure (columns S to Z), #N/A where there is none
    const int c0 = 18; // S, clear of the two charts
    const char *vh[] = {"detail row", "P (MPa)", "", "", "", "wet liquidus", "delta_3", "delta_2"};
    worksheet_write_string(view, 3, c0 - 1, "values the charts use", grey);
    for (int k = 0; k < 8; ++k)
        if (vh[k][0]) worksheet_write_string(view, 3, c0 + k, vh[k], head);
    for (int k = 0; k < 3; ++k)
        worksheet_write_formula(view, 3, c0 + 2 + k, ("=\"T \"&" + sval("phase" + std::to_string(k + 1))).c_str(), head);
    const std::string rowcol = "$" + Col(c0);
    auto dget = [&](int dcol, const std::string &r) {
        const std::string c = Col(dcol + lead), ix = "INDEX(Detail!$" + c + ":$" + c + "," + r + ")";
        return "IF(INDEX(Detail!$A:$A," + r + ")<>$B$1,NA(),IF(" + ix + "=\"\",NA()," + ix + "))";
    };
    const int dcols[7] = {d_p, d_liq + 1, d_liq + 2, d_liq + 3, d_liq, d_d3, d_d2};
    for (int k = 0; k < max_rows; ++k) {
        const int r = 4 + k;
        const std::string rr = rowcol + std::to_string(r + 1);
        worksheet_write_formula(view, r, c0, ("=$D$3+" + std::to_string(k)).c_str(), grey);
        for (int j = 0; j < 7; ++j) worksheet_write_formula(view, r, c0 + 1 + j, ("=" + dget(dcols[j], rr)).c_str(), nullptr);
    }

    // the two parabolas (columns AB to AI): coefficients, fitted range and vertex, then 41 points each
    const int f0 = 27; // AB
    worksheet_write_string(view, 3, f0, "3-phase fit", head);
    worksheet_write_string(view, 3, f0 + 1, "2-phase fit", head);
    const char *pn[] = {"a", "b", "c", "P min", "P max", "P", "from", "to"};
    for (int k = 0; k < 8; ++k) worksheet_write_string(view, 4 + k, f0 - 1, pn[k], grey);
    const char *kinds[2] = {"3phase", "2phase"};
    for (int j = 0; j < 2; ++j) {
        const std::string kind = kinds[j], cc = Col(f0 + j);
        const std::string src[6] = {"fit_a_" + kind, "fit_b_" + kind, "fit_c_" + kind, "fit_P_min_" + kind + "_MPa",
                                    "fit_P_max_" + kind + "_MPa", "P_" + kind + "_MPa"};
        for (int k = 0; k < 6; ++k) {
            const std::string c = scol(src[k]);
            const std::string f = c.empty() ? "=NA()"
                                            : "=IF(INDEX(Summary!$" + c + ":$" + c + ",$B$3)=\"\",NA(),INDEX(Summary!$" + c + ":$" + c + ",$B$3))";
            worksheet_write_formula(view, 4 + k, f0 + j, f.c_str(), nullptr);
        }
        // drawn over the fitted pressures, and out to the vertex if it lies beyond them (as in the tab)
        const std::string P = "$" + cc + "$10", lo = "$" + cc + "$8", hi = "$" + cc + "$9";
        worksheet_write_formula(view, 10, f0 + j, ("=IF(ISNA(" + P + ")," + lo + ",MIN(" + lo + "," + P + "))").c_str(), nullptr);
        worksheet_write_formula(view, 11, f0 + j, ("=IF(ISNA(" + P + ")," + hi + ",MAX(" + hi + "," + P + "))").c_str(), nullptr);
    }
    const int p0 = 29; // AD: x and y of the 3-phase curve, then of the 2-phase curve, then the vertices
    worksheet_write_string(view, 3, p0, "P, fit 3", head);
    worksheet_write_string(view, 3, p0 + 1, "fit 3 phases", head);
    worksheet_write_string(view, 3, p0 + 2, "P, fit 2", head);
    worksheet_write_string(view, 3, p0 + 3, "fit 2 phases", head);
    worksheet_write_string(view, 3, p0 + 4, "P vertex", head);
    worksheet_write_string(view, 3, p0 + 5, "vertex", head);
    for (int j = 0; j < 2; ++j) {
        const std::string cc = "$" + Col(f0 + j);
        const std::string a = cc + "$5", b = cc + "$6", c = cc + "$7", from = cc + "$11", to = cc + "$12";
        for (int k = 0; k <= 40; ++k) {
            const int r = 4 + k;
            const std::string x = Col(p0 + 2 * j) + std::to_string(r + 1);
            worksheet_write_formula(view, r, p0 + 2 * j,
                                    ("=IF(ISNA(" + a + "),NA(),IF(" + a + "<=0,NA()," + from + "+(" + to + "-" + from + ")*" +
                                     std::to_string(k) + "/40))").c_str(), nullptr);
            worksheet_write_formula(view, r, p0 + 2 * j + 1,
                                    ("=IF(ISNA(" + x + "),NA()," + a + "*" + x + "^2+" + b + "*" + x + "+" + c + ")").c_str(), nullptr);
        }
        const std::string P = cc + "$10", vx = Col(p0 + 4) + std::to_string(5 + j);
        worksheet_write_formula(view, 4 + j, p0 + 4, ("=" + P).c_str(), nullptr);
        worksheet_write_formula(view, 4 + j, p0 + 5, ("=IF(ISNA(" + vx + "),NA()," + a + "*" + vx + "^2+" + b + "*" + vx + "+" + c + ")").c_str(), nullptr);
    }

    auto range = [&](int col, int r1, int r2) {
        return "=Viewer!$" + Col(col) + "$" + std::to_string(r1 + 1) + ":$" + Col(col) + "$" + std::to_string(r2 + 1);
    };
    const int last = 4 + max_rows - 1;
    const lxw_color_t colors[3] = {0x2A78D6, 0xEB6834, 0x1BAF7A}, dark[2] = {0x184D8F, 0xA8401A};

    lxw_chart *ct = workbook_add_chart(wb, LXW_CHART_SCATTER_STRAIGHT_WITH_MARKERS);
    for (int k = 0; k < 3; ++k) {
        lxw_chart_series *se = chart_add_series(ct, range(c0 + 1, 4, last).c_str(), range(c0 + 2 + k, 4, last).c_str());
        chart_series_set_name(se, ("=Viewer!$" + Col(c0 + 2 + k) + "$4").c_str());
        lxw_chart_line l = Line(colors[k], 1.5);
        chart_series_set_line(se, &l);
        chart_series_set_marker_type(se, LXW_CHART_MARKER_CIRCLE);
        chart_series_set_marker_size(se, 5);
        lxw_chart_fill fl = {};
        fl.color = colors[k];
        chart_series_set_marker_fill(se, &fl);
        chart_series_set_marker_line(se, &l);
    }
    {
        lxw_chart_series *se = chart_add_series(ct, range(c0 + 1, 4, last).c_str(), range(c0 + 5, 4, last).c_str());
        chart_series_set_name(se, "wet liquidus");
        lxw_chart_line l = Line(0x8A8A8A, 1.0, LXW_CHART_LINE_DASH_DASH);
        chart_series_set_line(se, &l);
        chart_series_set_marker_type(se, LXW_CHART_MARKER_NONE);
    }
    chart_title_set_name(ct, "Saturation temperatures");
    chart_axis_set_name(ct->x_axis, "P (MPa)");
    chart_axis_set_name(ct->y_axis, "T (C)");
    if (tmin < tmax) {
        chart_axis_set_min(ct->y_axis, std::floor(tmin / 25.0) * 25.0);
        chart_axis_set_max(ct->y_axis, std::ceil(tmax / 25.0) * 25.0);
    }
    chart_legend_set_position(ct, LXW_CHART_LEGEND_BOTTOM);

    lxw_chart *cr = workbook_add_chart(wb, LXW_CHART_SCATTER_STRAIGHT_WITH_MARKERS);
    const char *rn[2] = {"delta_3 (3 phases)", "delta_2 (2 phases)"};
    for (int k = 0; k < 2; ++k) {
        lxw_chart_series *se = chart_add_series(cr, range(c0 + 1, 4, last).c_str(), range(c0 + 6 + k, 4, last).c_str());
        chart_series_set_name(se, rn[k]);
        lxw_chart_line l = Line(colors[k], 1.25);
        chart_series_set_line(se, &l);
        chart_series_set_marker_type(se, LXW_CHART_MARKER_CIRCLE);
        chart_series_set_marker_size(se, 5);
        lxw_chart_fill fl = {};
        fl.color = colors[k];
        chart_series_set_marker_fill(se, &fl);
        chart_series_set_marker_line(se, &l);
    }
    const char *fn[2] = {"fit, 3 phases", "fit, 2 phases"}, *vn[2] = {"P3", "P2"};
    for (int k = 0; k < 2; ++k) {
        lxw_chart_series *se = chart_add_series(cr, range(p0 + 2 * k, 4, 44).c_str(), range(p0 + 2 * k + 1, 4, 44).c_str());
        chart_series_set_name(se, fn[k]);
        lxw_chart_line l = Line(dark[k], 2.25);
        chart_series_set_line(se, &l);
        chart_series_set_marker_type(se, LXW_CHART_MARKER_NONE);
    }
    for (int k = 0; k < 2; ++k) {
        lxw_chart_series *se = chart_add_series(cr, range(p0 + 4, 4 + k, 4 + k).c_str(), range(p0 + 5, 4 + k, 4 + k).c_str());
        chart_series_set_name(se, vn[k]);
        lxw_chart_line none = {};
        none.none = LXW_TRUE;
        chart_series_set_line(se, &none);
        chart_series_set_marker_type(se, LXW_CHART_MARKER_DIAMOND);
        chart_series_set_marker_size(se, 10);
        lxw_chart_fill fl = {};
        fl.color = dark[k];
        chart_series_set_marker_fill(se, &fl);
        lxw_chart_line ml = Line(0xFFFFFF, 1.0);
        chart_series_set_marker_line(se, &ml);
    }
    chart_title_set_name(cr, "Residuals and parabola fits");
    chart_axis_set_name(cr->x_axis, "P (MPa)");
    chart_axis_set_name(cr->y_axis, "residual (C)");
    chart_axis_set_min(cr->y_axis, 0);
    if (pmin < pmax)
        for (lxw_chart *c : {ct, cr}) {
            chart_axis_set_min(c->x_axis, std::floor(pmin / 50.0) * 50.0);
            chart_axis_set_max(c->x_axis, std::ceil(pmax / 50.0) * 50.0);
        }
    chart_legend_set_position(cr, LXW_CHART_LEGEND_BOTTOM);

    lxw_chart_options opt = {};
    opt.x_scale = 1.45;
    opt.y_scale = 1.35;
    worksheet_insert_chart_opt(view, 18, 0, ct, &opt);
    worksheet_insert_chart_opt(view, 18, 6, cr, &opt);
    worksheet_activate(view);

    const lxw_error e = workbook_close(wb);
    if (e != LXW_NO_ERROR) {
        error = std::string("cannot write ") + xlsx + ": " + lxw_strerror(e);
        return false;
    }
    // -1 / +1 arrows in C1 (a form control spin button: Excel allows at most 30000)
    // (if it cannot be added, the workbook is still complete: the run number is typed in B1)
    // C1 is 16.71 characters (117 px) wide and 40 pt (53 px) tall; A and B are 117 and 327 px wide
    AddSpinButton(xlsx, "$B$1", 1, std::min(n_runs, 30000), 2, 0, 117, 53, 117 + 327, 0);
    return true;
}

} // namespace Geobarometer
