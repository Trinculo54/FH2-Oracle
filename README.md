# FH2 Oracle

Works out a Forza Horizon 2 (PC) car's Performance Index offline, with the game's own code.

`oracle.exe` loads your copy of the game's exe into its own process, without starting the game or needing a GPU. It
then builds each car the way the game does, from a game database, and runs the game's own PI lap. You can ask about a
stock car, any set of upgrade parts, a wheel swap or a tune, and against a changed database. The answer is the
game's, not a copy of its maths.

All 354 stock cars come out within 0.0001 of the PI the game stores for them (`Data_Car.PerformanceIndex`), with the
same class and shown PI. Upgraded cars checked in game matched exactly.

It's also a reference for anyone porting the game's physics: every number it prints comes from the game's code, so
another implementation can be checked against it.

## What you need

- **Your own copy of the game**: `forza_durango_release_final.exe` of 24 November 2015 (TimeDateStamp 0x565501ED),
  the build every FH2 PC mod targets. The oracle refuses any other build. No game files are in this repository.
- **A game database**: `media\Stripped\gamedbRC.slt` from the game folder, or a modded copy. It's opened read-only.
- To build: [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) (clang for Windows) and the
  [SQLite amalgamation](https://sqlite.org/download.html) (`sqlite3.c` and `sqlite3.h`).

## Building

From Git Bash or another shell with llvm-mingw's `bin` on PATH:

```
./build.sh <folder holding sqlite3.c and sqlite3.h>
```

It's built and tested with llvm-mingw. The build line puts `oracle.exe` at a fixed address (0x10000000) so that the
game's exe can be mapped at its own base, 0x140000000.

## Running

```
oracle.exe <game exe> <database> inputs\track.txt inputs\settings.txt <car id | @jobfile>...
```

It prints one line per car: `label id PI laptime`. PI runs from 0 to 1, as in `Data_Car.PerformanceIndex`;
`piclass.py` turns it into the class and the number the game shows (`display_pi`, `car_class`), reading the limits
from the database's `CarClasses` table. For example:

```
oracle.exe "C:\Games\FH2\forza_durango_release_final.exe" gamedbRC.slt inputs\track.txt inputs\settings.txt 247 365
```

The game folder (the one holding `media`) is taken from the exe's path. The oracle reads
`media\physics\suspension\*.xml` from it. Set `ORACLE_MEDIA` to use another folder.

Run up to about 100 cars per process: memory is never freed, so very long runs fill up.

### Job files

`@file` reads one car per line: `<label> <car id> [P <43 part ids>] [T <44 tune values>] [W <wheel id>]`.
`example.jobs` has three: the 2000GT stock, the same with its stock part ids written out, and with wheel 333.

- **P**: the part id in each of the 43 upgrade slots, -1 for an empty slot, in this order:
  1. Engine, Drivetrain, CarBody, Motor, Brakes, SpringDamper, AntiSwayFront, AntiSwayRear, TireCompound, RearWing,
     RimSizeFront, RimSizeRear;
  2. Camshaft, Valves, Displacement, PistonsCompression, FuelSystem, Ignition, Exhaust, Intake, Flywheel, Manifold,
     RestrictorPlate, OilCooling, SingleTurbo, TwinTurbo, QuadTurbo, SuperchargerCSC, SuperchargerDSC, Intercooler;
  3. Clutch, Transmission, Driveline, Differential;
  4. FrontBumper, RearBumper, Hood, SideSkirts, TireWidthFront, TireWidthRear, WeightReduction, ChassisStiffness;
  5. MotorParts (electric cars only; without it an electric car has no motor and its lap never ends).

  These are the `List_Upgrade*` ids, the same order as the `Career_Garage` columns. A stock car's ids are the rows
  with `IsStock=1`. Without P, the oracle reads the stock parts itself.
- **T**: 44 slider positions from 0 to 1, -1 for the car's default. In order: front downforce, rear downforce, final
  drive, brake pressure, brake balance, (unknown), centre torque, five unknown; then the front's tyre pressure,
  camber, toe, caster, spring, anti-roll bar, ride height, bump, damping, diff accel, diff decel; then the rear's in
  the same order, with caster's place unused; two unknown; then gears 1 to 8. (The PI doesn't change with tuning: the game works
  it out with default settings.)
- **W**: the wheel id (`List_Wheels`), with P only. -1 or none is the car's stock wheel.

### Inputs from your install

`inputs\` holds the stock game's two input files. If your install changes `PI.xml` or `PhysicsSettings.ini` (a mod
can put its own in `mediaoverride`), make inputs from your install instead, with Python 3:

```
python make_inputs.py "<game folder>" my-inputs
oracle.exe "<game folder>\forza_durango_release_final.exe" <database> my-inputs\track.txt my-inputs\settings.txt 247
```

`make_inputs.py` takes each file from the first of `mediaoverride`, `mediapc` and `media` that has it, the order the
game reads them in, and reads it the way the game does:

- `track.txt`, from PI.xml: the track width; then `min`, `max` (the PI time limits), `friction`, `corner`, `straight`
  and `laptime` (FWD, RWD, AWD) and `gears` (each gear's redline speed in mph); then one line per segment (straight
  length, corner radius, corner angle). The oracle uses the stock values for any of the named lines left out.
- `settings.txt`: one `offset type value ; key` line for each setting the ini sets. The oracle starts from the
  game's own defaults and applies these on top, as the game does. The key names, offsets and types are in
  `settings_keys.json`, read from the game's settings code.

### The game's performance test

With `ORACLE_STATS=1`, the oracle also runs the game's own car-stats routine (0x141044DA0) on each car, the one the
game runs when you install upgrades. It drives the car through the game's automated tests and prints one more line:

```
stats <label> SimPeakPower=... SimTimeTo60MPH=... SimTimeQuarterMile=... SimTopSpeed=... PI=... HandlingRating=...
```

The names are the `Data_Car` columns the game ships with these figures, in the same units (seconds, metres and
metres per second, radians per second for engine speeds). On stock cars the peak power and torque, the PI, the five
ratings, 0-60, 0-100 and the quarter-mile time come out as the database has them, or within one frame (1/60 s).
Quarter-mile and top speed are within 0.02%; braking distances come out up to 3% longer than the database's, and cornering grip within
0.4%, for reasons not yet known. It takes about a third of a second per car, and works with job lines (P and W were checked).

The car's class from this routine isn't printed: use `piclass.py` on the PI.

### For research

Environment variables that change what it does:

| Variable | Effect |
|---|---|
| `ORACLE_STATS=1` | Also runs the game's performance test on each car (see above). |
| `ORACLE_MEDIA=<folder>` | The folder holding `media`, instead of the exe's folder. |
| `ORACLE_VERBOSE=1` or `2` | Files read and the settings count; with 2, every SQL statement. |
| `ORACLE_PROBE=1` | Prints the car's mass, gears and grip, braking, drive and drag at 7 speeds instead of the lap. |
| `ORACLE_DUMP=<folder>` | Writes each car's built init block (0x38F0 bytes) as `init_<label>.bin`. |
| `ORACLE_SNAP=<folder>` | Writes the car object and the regions its methods read before each lap. |
| `ORACLE_CFG=b169=0,i170=-1` | Overrides bytes (b) or ints (i) of the car config, at hex offsets. 0x169 is ABS. |
| `ORACLE_WATCH=<hex>[,...]` | Hardware write watches (up to 4). Memory is laid out the same on every run. |
| `ORACLE_WATCHDOG=<ms>` | Prints where the run is stuck if it takes longer (default 60 s). |
| `ORACLE_TYRE=<cases>` | Runs the tyre heat, pressure and wear update (0x1412EEC00) on the first car, one case per line. |
| `ORACLE_FORCE=<cases>` | Runs the tyre force function (0x1412B3610) instead. |
| `ORACLE_TYRE_DUMP=<file>` | With either: writes the car object, its tyre models, the surface table and the settings. |

The case-line format is described in the comments in `oracle.c`.

## How it works

`oracle.c` maps the exe at its own base address, points its imports at today's Windows and C runtime DLLs, and
replaces a few of its functions: the memory allocator (with a fixed arena), its built-in SQLite (with ours), and its
file loading (reading from the game folder). Then it calls, in the game's code, the PI-input setup, the physics
settings' defaults, the car loader `InitCarDynInitFromDB` (0x141056210) and `ComputePI` (0x141046E00). The addresses
in it are for that one exe build only.

## Licence

MIT, see LICENSE. Forza Horizon 2 and its files belong to their owners. This repository holds none of them; you
need your own copy of the game.
