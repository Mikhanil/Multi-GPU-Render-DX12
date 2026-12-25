#pragma once

#include <Windows.h>
#include <msopc.h>
#include <wrl/client.h>

#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <string_view>

#pragma comment(lib, "ole32.lib")

namespace GrassTransferWorkbook
{
    class Sheet
    {
    public:
        explicit Sheet(unsigned lastColumn) : lastColumn(lastColumn)
        {
            xml.imbue(std::locale::classic());
            xml << std::setprecision(10)
                << R"(<worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main">)"
                << R"(<sheetViews><sheetView workbookViewId="0"><pane ySplit="1" topLeftCell="A2" activePane="bottomLeft" state="frozen"/></sheetView></sheetViews>)"
                << R"(<cols><col min="1" max="1" width="32" customWidth="1"/><col min="2" max=")"
                << lastColumn << R"(" width="23" customWidth="1"/></cols><sheetData>)";
        }

        void BeginRow()
        {
            column = 0;
            xml << "<row r=\"" << ++row << "\">";
        }

        void EndRow() { xml << "</row>"; }
        void Blank() { ++column; }

        void Text(std::wstring_view value, bool heading = false)
        {
            Cell();
            if (heading)
                xml << R"( s="1")";
            xml << R"( t="inlineStr"><is><t xml:space="preserve">)";
            const int size = static_cast<int>(value.size());
            std::string utf8(WideCharToMultiByte(CP_UTF8, 0, value.data(), size, nullptr, 0, nullptr, nullptr), '\0');
            if (!utf8.empty())
                WideCharToMultiByte(CP_UTF8, 0, value.data(), size, utf8.data(), static_cast<int>(utf8.size()), nullptr, nullptr);
            for (const unsigned char ch : utf8)
            {
                switch (ch)
                {
                case '&': xml << "&amp;"; break;
                case '<': xml << "&lt;"; break;
                case '>': xml << "&gt;"; break;
                default: if (ch >= 32) xml << ch; break;
                }
            }
            xml << "</t></is></c>";
        }

        template<class T> void Number(T value)
        {
            if (!std::isfinite(static_cast<double>(value)))
            {
                Blank();
                return;
            }
            Cell();
            xml << "><v>" << value << "</v></c>";
        }

        std::string Finish(bool filter)
        {
            xml << "</sheetData>";
            if (filter)
                xml << "<autoFilter ref=\"A1:" << ColumnName(lastColumn) << row << "\"/>";
            xml << "</worksheet>";
            return xml.str();
        }

    private:
        static std::string ColumnName(unsigned index)
        {
            std::string name;
            while (index)
            {
                --index;
                name.insert(name.begin(), static_cast<char>('A' + index % 26));
                index /= 26;
            }
            return name;
        }

        void Cell() { xml << "<c r=\"" << ColumnName(++column) << row << "\""; }

        std::ostringstream xml;
        unsigned lastColumn;
        unsigned row = 0;
        unsigned column = 0;
    };

    inline void Save(const wchar_t* path, const std::string& summary, const std::string& frames,
                     const std::string& comparison)
    {
        using Microsoft::WRL::ComPtr;
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE)
            throw std::runtime_error("Cannot initialize COM for the grass transfer workbook.");
        struct ComScope
        {
            HRESULT result;
            ~ComScope() { if (SUCCEEDED(result)) CoUninitialize(); }
        } com{initialized};
        const auto check = [](HRESULT result)
        {
            if (FAILED(result))
                throw std::runtime_error("Cannot write the grass transfer workbook. HRESULT: " + std::to_string(result));
        };
        ComPtr<IOpcFactory> factory;
        check(CoCreateInstance(__uuidof(OpcFactory), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf())));
        ComPtr<IOpcPackage> package;
        check(factory->CreatePackage(package.GetAddressOf()));
        ComPtr<IOpcPartSet> parts;
        check(package->GetPartSet(parts.GetAddressOf()));
        const auto addPart = [&](const wchar_t* name, const wchar_t* type, const std::string& content)
        {
            ComPtr<IOpcPartUri> uri;
            check(factory->CreatePartUri(name, uri.GetAddressOf()));
            ComPtr<IOpcPart> part;
            check(parts->CreatePart(uri.Get(), type, OPC_COMPRESSION_NORMAL, part.GetAddressOf()));
            ComPtr<IStream> stream;
            check(part->GetContentStream(stream.GetAddressOf()));
            ULONG written = 0;
            check(stream->Write(content.data(), static_cast<ULONG>(content.size()), &written));
            if (written != content.size())
                throw std::runtime_error("Incomplete grass transfer workbook part.");
            return part;
        };
        const auto link = [&](IOpcRelationshipSet& relationships, const wchar_t* id,
                              const wchar_t* target, const wchar_t* type)
        {
            ComPtr<IOpcPartUri> uri;
            check(factory->CreatePartUri(target, uri.GetAddressOf()));
            ComPtr<IOpcRelationship> relationship;
            check(relationships.CreateRelationship(id, type, uri.Get(), OPC_URI_TARGET_MODE_INTERNAL,
                                                   relationship.GetAddressOf()));
        };
        const auto workbook = addPart(L"/xl/workbook.xml",
            L"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml",
            R"(<workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets><sheet name="Summary" sheetId="1" r:id="rId1"/><sheet name="Frames" sheetId="2" r:id="rId2"/><sheet name="Wind vs Cull" sheetId="3" r:id="rId4"/></sheets></workbook>)");
        constexpr auto worksheetType = L"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml";
        addPart(L"/xl/worksheets/summary.xml", worksheetType, summary);
        addPart(L"/xl/worksheets/frames.xml", worksheetType, frames);
        addPart(L"/xl/worksheets/wind-cull.xml", worksheetType, comparison);
        addPart(L"/xl/styles.xml", L"application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml",
            R"(<styleSheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main">)"
            R"(<fonts count="2"><font><sz val="11"/><name val="Calibri"/></font><font><b/><sz val="11"/><color rgb="FFFFFFFF"/><name val="Calibri"/></font></fonts>)"
            R"(<fills count="3"><fill><patternFill patternType="none"/></fill><fill><patternFill patternType="gray125"/></fill><fill><patternFill patternType="solid"><fgColor rgb="FF234667"/><bgColor indexed="64"/></patternFill></fill></fills>)"
            R"(<borders count="1"><border><left/><right/><top/><bottom/><diagonal/></border></borders>)"
            R"(<cellStyleXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0"/></cellStyleXfs>)"
            R"(<cellXfs count="2"><xf numFmtId="0" fontId="0" fillId="0" borderId="0" xfId="0"/><xf numFmtId="0" fontId="1" fillId="2" borderId="0" xfId="0" applyFont="1" applyFill="1" applyAlignment="1"><alignment wrapText="1" vertical="center"/></xf></cellXfs>)"
            R"(<cellStyles count="1"><cellStyle name="Normal" xfId="0" builtinId="0"/></cellStyles></styleSheet>)");
        ComPtr<IOpcRelationshipSet> rootLinks;
        check(package->GetRelationshipSet(rootLinks.GetAddressOf()));
        link(*rootLinks.Get(), L"rId1", L"/xl/workbook.xml",
             L"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument");
        ComPtr<IOpcRelationshipSet> workbookLinks;
        check(workbook->GetRelationshipSet(workbookLinks.GetAddressOf()));
        constexpr auto worksheetLink = L"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet";
        link(*workbookLinks.Get(), L"rId1", L"/xl/worksheets/summary.xml", worksheetLink);
        link(*workbookLinks.Get(), L"rId2", L"/xl/worksheets/frames.xml", worksheetLink);
        link(*workbookLinks.Get(), L"rId4", L"/xl/worksheets/wind-cull.xml", worksheetLink);
        link(*workbookLinks.Get(), L"rId3", L"/xl/styles.xml",
             L"http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles");
        ComPtr<IStream> output;
        check(factory->CreateStreamOnFile(path, OPC_STREAM_IO_WRITE, nullptr, FILE_ATTRIBUTE_NORMAL, output.GetAddressOf()));
        check(factory->WritePackageToStream(package.Get(), OPC_WRITE_DEFAULT, output.Get()));
    }
}
