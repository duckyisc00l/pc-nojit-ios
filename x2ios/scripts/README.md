# scripts

Entry points users run directly go here, returning non-zero on errors. Scripts that agents and other tools call internally go in `tools/`.

Planned: `build_ipa_from_pc.py <game directory>`. With no matching profile it first writes a survey report and a provisional profile, then does its best to produce an IPA that may not start yet.
