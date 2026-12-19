# Ghid importare programe irigare din .xlsx

## Introducere

Dispozitivul permite importarea programelor de irigare dintr-un fișier Excel (.xlsx) direct din interfața web. Aceasta permite salvarea și restaurarea configurațiilor, precum și crearea de programe în Excel.

## Cum să folosești feature-ul de import

### 1. Descarcă template-ul

1. Accesează interfața web a dispozitivului: `http://irigarewemos.local/` (sau IP-ul dispozitivului)
2. Mergi la tab-ul **PROGRAM**
3. Apasă butonul **TEMPLATE IMPORT**
4. Fișierul `template_irigare.xlsx` se va descărca automat

### 2. Editează template-ul în Excel

Deschide fișierul descărcat în Microsoft Excel, Google Sheets sau LibreOffice Calc.

**Structura fișierului:**

| Coloană | Descriere | Format | Exemplu |
|---------|-----------|--------|---------|
| A | Releu (nr) | 1-8 | `1` |
| B | Denumire zonă | Text (max 24 caractere) | `ZONA GRĂDINĂ` |
| C | Zile active | Abrevieri separate prin spații | `L Mi V` |
| D | Ciclu # | 1-6 | `1` |
| E | Ora start | HH:MM (24h) | `06:00` |
| F | Durată | Minute (pozitiv) | `20` |
| G | Ora sfârșit | Calculat (ignorat la import) | — |
| H | Suprapuneri | Info (ignorat la import) | — |

**Abreviații zile:**
- `D` = Duminică
- `L` = Luni
- `M` = Marți
- `Mi` = Miercuri
- `J` = Joi
- `V` = Vineri
- `S` = Sâmbătă

### 3. Exemple de date

**Exemplul 1 — Singur ciclu pe releu 1:**
```
1 | ZONA 1 | L Mi V | 1 | 06:00 | 20 | 06:20 |
```
*Pornire luni, miercuri, vineri la 06:00 pentru 20 minute*

**Exemplul 2 — Două cicluri pe releu 1:**
```
1 | ZONA 1 | L Mi V | 1 | 06:00 | 20 | 06:20 |
1 | ZONA 1 | L Mi V | 2 | 18:00 | 15 | 18:15 |
```
*Două cicluri în aceeași zi: 06:00-06:20 și 18:00-18:15*

**Exemplul 3 — Cicluri pe relee diferite:**
```
1 | ZONA 1     | L Mi V   | 1 | 06:00 | 20 | 06:20 |
2 | ZONA 2     | L J V S  | 1 | 08:00 | 30 | 08:30 |
1 | ZONA 1     | L Mi V   | 2 | 18:00 | 15 | 18:15 |
```

### 4. Restricții importante

1. **Maxim 6 cicluri per releu** — dacă pui mai multe, vor fi ignorate
2. **Releu must be 1-8** — numerele în afara acestui interval vor fi ignorate
3. **Zile invalid** — vor fi ignorate (ex: `Luni` vs `L`)
4. **Durata trebuie > 0** — rândurile cu durată 0 sau negativă vor fi ignorate
5. **Ora trebuie HH:MM** — format 24h obligatoriu (ex: `06:00` nu `6:00`)

### 5. Cum să imporți fișierul

1. Mergi la tab-ul **PROGRAM**
2. Apasă butonul **IMPORTĂ DIN .xlsx**
3. Selectează fișierul .xlsx editat
4. Programele se vor încărca în interfață automat
5. Verifi datele sunt corecte în interfață
6. Apasă **SALVEAZĂ PROGRAMĂRILE** pentru a salva în dispozitiv

## Troubleshooting

| Problemă | Cauză | Soluție |
|----------|-------|---------|
| Fișierul nu se încarcă | Format gresit sau fișier corupt | Descarcă din nou template-ul |
| Unele zone nu apar | Numărul releului < 1 sau > 8 | Corectează coloanele A |
| Ciclurile dispar | > 6 cicluri per releu | Știerge ciclurile în plus |
| Zile nu se parseaza | Format incorect (ex: `Luni` vs `L`) | Foloseste abrevieri: L, M, Mi, J, V, S, D |
| Ora nu e recognoscuta | Format incorect (ex: `6:00` vs `06:00`) | Foloseste format HH:MM, 24h |

## Export existent

Puteți și **DESCĂRCA SITUAȚIE CICLURI (.xlsx)** care va conține o snapshot cu toată configurația actuală (include și detectarea suprapunerilor). Acest fișier poate fi editat și re-importat.

## Backward compatibility

- Dacă ati descărcat un fișier export cu secțiunea "SUPRAPUNERI DETECTATE", aceasta va fi ignorată la import
- Coloanele G și H sunt ignorate la import și pot fi șterse din template

## Note tehnice

- Fișierele sunt în format XLSX standard (ZIP cu conținut XML)
- Parsarea se face în browser (JavaScript), nu pe server
- Maxim 8 relee (0-7 indexare internă, 1-8 în UI)
- Zile sunt salvate ca bit-mask: bit0=Duminică ... bit6=Sâmbătă
- startMin sunt minute de la miezul nopții (0-1439)

---

**Versiune:** 1.0
**Ultimă actualizare:** martie 2026
