#!/usr/bin/env python3
"""
Generate template XLSX file for relay program import.
Requires: openpyxl library (pip install openpyxl)
"""

import sys
from datetime import datetime

try:
    from openpyxl import Workbook
    from openpyxl.styles import Font, PatternFill, Border, Side, Alignment
except ImportError:
    print("Error: openpyxl not installed. Install with: pip install openpyxl")
    sys.exit(1)


def create_template():
    """Create template XLSX file for import."""
    wb = Workbook()
    ws = wb.active
    ws.title = "Template"

    # Title row
    title_cell = ws['A1']
    title_cell.value = "TEMPLATE IMPORT — PROGRAM IRIGARE"
    title_cell.font = Font(bold=True, size=13, color="1B5E20")

    # Empty row
    ws.append([])

    # Header row (row 3)
    headers = ['Releu', 'Denumire', 'Zile active', 'Ciclu #', 'Ora start', 'Durată (min)', 'Ora sfârșit', 'Suprapunere cu']
    ws.append(headers)

    # Style headers
    header_fill = PatternFill(start_color="E3F2FD", end_color="E3F2FD", fill_type="solid")
    header_font = Font(bold=True, color="0D47A1")
    border = Border(
        left=Side(style='thin', color='90A4AE'),
        right=Side(style='thin', color='90A4AE'),
        top=Side(style='thin', color='90A4AE'),
        bottom=Side(style='thin', color='90A4AE')
    )

    for col_num, header in enumerate(headers, 1):
        cell = ws.cell(row=3, column=col_num)
        cell.value = header
        cell.fill = header_fill
        cell.font = header_font
        cell.border = border
        cell.alignment = Alignment(horizontal='center', vertical='center')

    # Example data rows
    examples = [
        [1, "ZONA 1", "L Mi V", 1, "06:00", 20, "06:20", ""],
        [1, "ZONA 1", "L Mi V", 2, "18:00", 15, "18:15", ""],
        [2, "ZONA 2", "L J V S", 1, "08:00", 30, "08:30", ""],
    ]

    data_fill = PatternFill(start_color="E8F5E9", end_color="E8F5E9", fill_type="solid")

    for row_num, example in enumerate(examples, 4):
        for col_num, value in enumerate(example, 1):
            cell = ws.cell(row=row_num, column=col_num)
            cell.value = value
            cell.fill = data_fill
            cell.border = border
            if col_num in [1, 4, 6]:  # Numeric columns
                cell.alignment = Alignment(horizontal='right')
            else:
                cell.alignment = Alignment(horizontal='left')

    # Set column widths
    col_widths = [8, 22, 18, 8, 11, 14, 12, 55]
    for col_num, width in enumerate(col_widths, 1):
        ws.column_dimensions[chr(64 + col_num)].width = width

    # Add instructions sheet
    instructions_ws = wb.create_sheet("Instrucțiuni")

    instructions = [
        ["GHID DE FOLOSIRE"],
        [],
        ["Coloane (tab Template):"],
        ["A", "Releu (1-8)"],
        ["B", "Denumire zonă (max 24 caractere)"],
        ["C", "Zile active (ex: L Mi V, D L M Mi J V S)"],
        ["D", "Ciclu # (1-6)"],
        ["E", "Ora start (HH:MM, format 24h)"],
        ["F", "Durată (minute, > 0)"],
        ["G", "Ora sfârșit (calculat, ignorat la import)"],
        ["H", "Suprapuneri (ignorat la import)"],
        [],
        ["Abreviații zile:"],
        ["D", "Duminică"],
        ["L", "Luni"],
        ["M", "Marți"],
        ["Mi", "Miercuri"],
        ["J", "Joi"],
        ["V", "Vineri"],
        ["S", "Sâmbătă"],
        [],
        ["Restricții:"],
        ["- Maxim 6 cicluri pe releu"],
        ["- Releu must be 1-8"],
        ["- Durată must be > 0"],
        ["- Oră must be HH:MM (24h format)"],
        [],
        ["Exemplu 1: Singur ciclu"],
        ["1", "ZONA 1", "L Mi V", "1", "06:00", "20"],
        [],
        ["Exemplu 2: Două cicluri pe releu"],
        ["1", "ZONA 1", "L Mi V", "1", "06:00", "20"],
        ["1", "ZONA 1", "L Mi V", "2", "18:00", "15"],
    ]

    for row_data in instructions:
        instructions_ws.append(row_data)

    # Style instructions sheet
    title_cell_inst = instructions_ws['A1']
    title_cell_inst.font = Font(bold=True, size=14)

    # Save file
    output_file = "template_irigare.xlsx"
    wb.save(output_file)
    print(f"✓ Template generat: {output_file}")
    print(f"  Data: {datetime.now().strftime('%Y-%m-%d %H:%M:%S')}")
    print(f"  Deschide fișierul și editeaza datele în tab 'Template'")


if __name__ == "__main__":
    create_template()
