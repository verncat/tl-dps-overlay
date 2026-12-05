"""Run against history_storage.cpp + src/history.cpp built as one Windows exe."""
from contextlib import contextmanager, closing
import os
import pathlib
import shutil
import sqlite3
import subprocess
import sys
import uuid


@contextmanager
def temporary_workdir(parent):
    work = parent / ('history-test-' + uuid.uuid4().hex)
    work.mkdir()
    try:
        yield work
    finally:
        shutil.rmtree(work)


def main():
    exe = pathlib.Path(sys.argv[1]).resolve(strict=True)
    with temporary_workdir(exe.parent) as work:
        appdata = work / 'Локальные данные'

        def run(mode):
            subprocess.run([exe, mode], cwd=work, check=True, env={**os.environ, 'LOCALAPPDATA': str(appdata)})

        run('default')
        assert (appdata / 'tl-dps-overlay' / 'history.sqlite3').is_file()
        run('save')
        path = pathlib.Path(work) / 'history-test-Данные' / 'history.sqlite3'
        assert path.is_file(), path
        with closing(sqlite3.connect(path)) as db:
            combat = db.execute('SELECT * FROM combats').fetchall()
            assert combat == [(1, 1700000000000, 1700000001250, 1250, 135, 65, 110, 'reset')], combat
            participants = db.execute('SELECT * FROM participants ORDER BY participant_id').fetchall()
            assert participants == [
                (1, 'player-1', 'Имя', 100, 25, 50, 900),
                (1, 'player-2', "O'Brien", 35, 40, 60, 1100),
            ], participants
            db.execute("""CREATE TRIGGER reject_participant BEFORE INSERT ON participants
                        WHEN NEW.participant_id = 'reject-me' BEGIN
                        SELECT RAISE(ABORT, 'test trigger'); END""")
            db.commit()
            run('overflow')
            run('rollback')
            assert db.execute('SELECT * FROM combats').fetchall() == combat
            assert db.execute('SELECT * FROM participants ORDER BY participant_id').fetchall() == participants
            run('save')
            assert db.execute('SELECT id FROM combats ORDER BY id').fetchall() == [(1,), (2,)]
            assert db.execute('SELECT combat_id, count(*) FROM participants GROUP BY combat_id ORDER BY combat_id').fetchall() == [(1, 2), (2, 2)]
            assert db.execute('PRAGMA integrity_check').fetchone() == ('ok',)
    print('history storage: Unicode, totals, overflow, transaction rollback, and reopen passed')


if __name__ == '__main__':
    main()
