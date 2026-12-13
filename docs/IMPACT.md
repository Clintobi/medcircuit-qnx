# Impact: which real errors each rule stops

MedCircuit sits between an infusion pump and the patient. Every rule
in this build maps to a kind of medication error that has been
documented, reported to regulators, or warned about by a regulator.
Where a published number exists and I could read the source myself,
it is in the table. Where I have not checked a number, the table says
so instead of guessing.

## The size of the problem

- From 2005 through 2009 the US FDA received about **56,000 adverse
  event reports** for infusion pumps, and there were **87 infusion pump
  recalls**, 14 of them Class I (the most serious).
  [FDA Infusion Pump Improvement Initiative white paper](https://www.fda.gov/medical-devices/infusion-pumps/white-paper-infusion-pump-improvement-initiative)
- In a direct observation of 3,172 infusions in US and English
  hospitals, the **wrong rate** was found on 4.6% of US infusions and
  7.6% of English ones, and the **drug library was not used** on 10.3%
  of US infusions and 10.5% of English smart-pump infusions.
  (Blandford et al., *Drug Safety* 2019, comparing the US study of
  Schnock et al. 2017 with an English replication.)
  [PMC6739270](https://pmc.ncbi.nlm.nih.gov/articles/PMC6739270)

## Rule to error

| Rule | What it blocks | The documented error | Published figure |
|---|---|---|---|
| 01 Paracetamol cap | More than 4 g in 24 h, or more than 2 g with low weight or liver risk | Ten-fold IV paracetamol overdose from mg vs mL confusion | 23 accidental overdoses worldwide in infants under 1 year, one fatal; most were 10-fold. [MHRA Drug Safety Update, 2010](https://www.gov.uk/drug-safety-update/intravenous-paracetamol-perfalgan-risk-of-accidental-overdose) |
| 12 Paediatric paracetamol | Weight-banded 24 h cap for children | Same error, in children | Same MHRA source: 7 UK reports of overdose in infants and neonates |
| 05 Methotrexate weekly | A daily schedule for a weekly drug | Daily instead of weekly dosing | 25 deaths and 48 serious outcomes over 4 years, many from daily dosing (Moore, Walsh, Cohen, *AJHP* 2004, cited in Grissinger, *P&T* 2018). [PMC5871236](https://pmc.ncbi.nlm.nih.gov/articles/PMC5871236) |
| 06 Insulin and hypoglycaemia | Raising insulin when glucose is under 3.9 mmol/L | Insulin given into hypoglycaemia | 9 deaths and 37 severe-harm incidents involving insulin in NHS reports, 2005 to 2010 (Cousins, Gerrett, Warner, *Br J Clin Pharmacol* 2011). [PMC3477327](https://pmc.ncbi.nlm.nih.gov/articles/PMC3477327) |
| 10 Opioid plus benzodiazepine | Starting an opioid while a benzodiazepine runs | Combined respiratory depression | FDA boxed warning, 31 Aug 2016. Overdose deaths involving both rose from 0.6 to 1.7 per 100,000 (2004 to 2011); the share of opioid overdose deaths also involving benzodiazepines rose from 18% to 31%. [FDA](https://www.fda.gov/Drugs/DrugSafety/ucm518473.htm) |
| 09 Warfarin plus TMP-SMX | Co-trimoxazole for a patient on warfarin | Bleeding from a known interaction | Adjusted odds ratio **3.84** (95% CI 2.33 to 6.33) for upper GI bleeding admission, in 134,637 older warfarin users (Fischer et al., *Arch Intern Med* 2010). |
| 08 ACE inhibitor in pregnancy | An ACE inhibitor when the patient is pregnant | Fetal harm | 209 first-trimester exposures among 29,507 births; risk ratio **2.71** for major malformations (Cooper et al., *NEJM* 2006). [Summary](https://www.nature.com/articles/ncpneph0256-nrcardio) |
| 02 Metformin and eGFR | Metformin when eGFR is under 30 | Lactic acidosis in severe kidney disease | Labelled contraindication. No figure claimed here. |
| 03 NSAID plus anticoagulant | An NSAID on top of an anticoagulant | Bleeding | Well-known interaction. No figure claimed here. |
| 04 Penicillin anaphylaxis | A penicillin for a patient with penicillin anaphylaxis | Giving a drug the chart says the patient reacts to | No figure claimed here. |
| 11 Amiodarone plus ciprofloxacin | The two together | QT prolongation and arrhythmia | Both carry QT warnings. No figure claimed here. |
| 07 Shock triage | Flags systolic BP under 90 with heart rate over 120 | Missed deterioration | Alert rule, not a block. No figure claimed here. |

## Hazard table (ISO 14971 style)

This is the short form of a hazard analysis for the guardian as a
pump accessory. It is not a certified risk file. The SLM, secpol and
load rows are built on this branch; their first run on a real QNX
8.0 SDP is the recorded demo run.

| Hazard | Cause | Harm | Control in MedCircuit | Evidence |
|---|---|---|---|---|
| Overdose programmed | Wrong number typed, mg vs mL, wrong schedule | Toxicity, death | Proven rule circuit returns BLOCK before the change takes effect | Pump run, evidence 04; selftest 55/55 |
| Drug library bypassed | Library skipped or soft limit overridden | Same as above | The check is not optional: the pump cannot apply a change without a verdict | `failclosed_roundtrip` in `pump.c` |
| Rule implemented wrongly | Hand-coded logic bug | Unsafe dose passes | Rules compiled to circuits, proven with Z3; C engine matches the reference on 478,467 cases | `make test`; `tests/crosscheck-results.txt` |
| Pump software crashes mid-check | Device fault | Unknown dose state | Guardian is a separate process; SLM restarts the pump; the run resumes and the next unsafe dose is still blocked | Evidence 05; `pumpctl crash-mid` |
| Guardian process dies | Fault in the guardian | Unchecked doses | Fail closed: the pump holds and changes nothing until the guardian is back; SLM restarts it | `pumpctl watch` with `slay` |
| Rogue process impersonates the guardian | Malware or a bad update | Fake PASS verdicts | secpol: only the guardian type may attach `medcircuit/guardian` | `mc-fake-guardian.sh` (secure image) |
| Verdict arrives too late under load | CPU contention | Delayed or skipped checks | Guardian at real-time priority; benchmark under load | `bench --load N` |
| No record of what happened | Missing audit | Errors cannot be reviewed | Every decision logged on the device, including the one in flight at a crash | `decision_log.jsonl` |

## Why a proven circuit beats a drug library

Smart pumps already carry drug libraries. They help, but they have two
gaps that show up in the data above.

1. **They can be skipped or overridden.** Soft limits are warnings a
   busy nurse can click through, and the library itself was not used
   on about one in ten observed US infusions. MedCircuit's check is in
   the path: no verdict, no dose change.
2. **Nobody proves the library logic.** A drug library is a table
   someone typed, plus pump firmware that interprets it. MedCircuit's
   rules are compiled into circuits and proven before they ship, and
   the code on the device is checked against the proven reference.

MedCircuit does not replace the drug library or the nurse. It adds a
last check that cannot be talked out of a rule.
