# usage: python -I piclass.py [gamedb.slt]   checks the PI-to-class and PI-to-display formulas against every stock car
# Class: game+0x10499B0. Display PI: game+0x104C8D0. Limits: CarClasses (read by CCarClassCalculator 0x1410428E0).
import sqlite3, sys

DB = sys.argv[1] if len(sys.argv) > 1 else 'gamedb.slt'
d = sqlite3.connect(f'file:{DB}?mode=ro', uri=True)
CLASSES = d.execute('select Id, MaxPerformanceIndex, MaxDisplayPerformanceIndex from CarClasses order by Id').fetchall()
T = [c[1] for c in CLASSES]          # internal limit, a double in the game
D = [c[2] for c in CLASSES]          # display limit, an int


def clamp(pi):
    return min(max(pi, 0.0), 1.0)   # 1.0 is the double at game+0x1423635C8


def car_class(pi):
    p = clamp(pi)
    for i in range(8):
        if not p > T[i]:
            return i
    return 7


def display_pi(pi):
    p = clamp(pi)
    i = car_class(p)
    hi = D[i] + 1.0
    upper = int(hi - 1.0)
    if i == 0:
        v = int(p / T[0] * (hi - 100.0) + 100.0)
        return 100 if v < 100 else min(v, upper)
    lo = D[i - 1] + 1.0
    v = int((p - T[i - 1]) / (T[i] - T[i - 1]) * (hi - lo) + lo)
    return int(lo) if v < int(lo) else min(v, upper)


if __name__ == '__main__':
    assert display_pi(0) == 100 and display_pi(T[0]) == D[0] and display_pi(T[3]) == D[3]
    rows = d.execute('select Id, MediaName, PerformanceIndex, ClassID from Data_Car').fetchall()
    bad = [(r[1], r[2], r[3], car_class(r[2])) for r in rows if car_class(r[2]) != r[3]]
    print(f'{len(rows)} cars: ClassID equals the class of PerformanceIndex for {len(rows) - len(bad)}')
    for b in bad[:20]:
        print('  differs:', b)
    for name in ('TOY_2000GT_69', 'FER_LaFerrari_13', 'ALF_155_92', 'REN_ClioRS_13'):
        r = d.execute('select PerformanceIndex, ClassID from Data_Car where MediaName = ?', (name,)).fetchone()
        if r:
            print(f'{name}: PerformanceIndex {r[0]:.6f} -> class {car_class(r[0])} (stored {r[1]}), shown PI {display_pi(r[0])}')
