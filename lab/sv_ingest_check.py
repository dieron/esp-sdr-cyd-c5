"""Load a SURVEY session (files as on the card, NNNN_kind.csv) with the real
survey service code: python sv_ingest_check.py <service dir> <session dir>"""
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, sys.argv[1])
from survey import db, ingest  # noqa: E402

with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as d:
    conn = db.connect(Path(d) / "survey.db")
    r = ingest.ingest_session(conn, "C5TEST", 7, Path(sys.argv[2]))
    print(r)
    print("channels:", [tuple(x) for x in conn.execute(
        "SELECT channel, COUNT(*) FROM wifi_sighting GROUP BY channel ORDER BY channel")])
    print("names:", len(conn.execute("SELECT DISTINCT ssid FROM wifi_sighting").fetchall()))
    print("summary devices:", conn.execute("SELECT COUNT(*) FROM device_summary").fetchone()[0],
          "unique in rows:", conn.execute(
              "SELECT (SELECT COUNT(DISTINCT bssid) FROM wifi_sighting) + "
              "(SELECT COUNT(DISTINCT mac) FROM ble_sighting)").fetchone()[0])
    conn.close()
