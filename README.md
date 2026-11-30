# Haptic Slope: Force Touch haptika MacBookPro12,1-hez (Early 2015, 13")

Állítható kattintáserősség, vagy teljesen kikapcsolt haptikus visszajelzés Linuxon.

> **Kísérleti, még nem tesztelt.** A protokollt a Magic Trackpad 2-n fejtették vissza
> (ugyanaz a Force Touch generáció). Hogy a MacBook belső trackpadje is ugyanígy
> viselkedik-e, azt az 1. lépés dönti el. Minden beállítás ideiglenes:
> újraindítás után a trackpad gyári állapotba kerül.

## Hogyan működik

| Parancs a trackpadnek | Mit csinál |
|---|---|
| Feature report `0x21` `[0x21, 0x01]` | **host-click mód**: a firmware nem kattint és nem rezeg magától |
| Output report `0x53` (14 bájt) | egyetlen rezgés (kattintás-érzet), állítható erősséggel |

A `bcm5974_haptic` modul a gyári `bcm5974` meghajtó módosított változata:

- `haptic_mode=0`: gyári működés
- `haptic_mode=1`: host-click, a modul maga ad rezgést a megadott erősséggel
- `haptic_mode=2`: host-click, **semmilyen rezgés**

## 1. lépés: kipróbálás (a modul telepítése nélkül)

Ehhez kell egy külső egér, vagy a billentyűzet, mert a teszt alatt a trackpad pár
másodpercre megáll.

```bash
sudo apt install python3-usb        # Fedora: python3-pyusb, Arch: python-pyusb
```

```bash
sudo ./ft-probe.py info
```

Ez megmutatja, hogy a trackpad deklarálja-e a `0x21` és a `0x53` reportot.

```bash
sudo ./ft-probe.py watch
```

Nyomd meg és nyomd erősebben a trackpadet, és figyeld a `button` és a `pressure` oszlopot.

```bash
sudo ./ft-probe.py watch --host-click
```

**Ez a döntő teszt.** Ha kattintáskor **nem érzel rezgést**, a kikapcsolás működik.
Nézd meg azt is, hogy a `button` oszlop még vált-e 1-re.

```bash
sudo ./ft-probe.py buzz
```

Ez három kattintás-rezgést kér, a trackpad érintése nélkül. Ha nem érzel semmit,
próbáld így is:

```bash
sudo ./ft-probe.py buzz --via output
```

```bash
sudo ./ft-probe.py buzz --strength 0x3f
```

Ha bármi elakadna:

```bash
sudo ./ft-probe.py restore
```

**Kérlek, küldd el mindegyik parancs kimenetét.** Ezekből derül ki, mely részek
működnek, és milyen alapértékek kellenek a modulba (főleg a `click_pressure`).

## 2. lépés: a modul telepítése

```bash
sudo apt install build-essential linux-headers-$(uname -r) dkms
```

```bash
sudo mkdir -p /usr/src/bcm5974-haptic-0.1
```

```bash
sudo cp bcm5974_haptic.c Makefile dkms.conf /usr/src/bcm5974-haptic-0.1/
```

```bash
sudo dkms install bcm5974-haptic/0.1
```

```bash
sudo cp bcm5974-haptic.conf /etc/modprobe.d/
```

```bash
sudo cp ft-haptic /usr/local/bin/
```

```bash
sudo modprobe -r bcm5974 && sudo modprobe bcm5974_haptic
```

A DKMS minden kernelfrissítés után magától újrafordítja a modult.

## Használat

```bash
sudo ft-haptic off        # nincs haptika
```

```bash
sudo ft-haptic light      # gyenge
```

```bash
sudo ft-haptic medium     # közepes (a macOS alapértékéhez hasonló)
```

```bash
sudo ft-haptic firm       # erős
```

```bash
sudo ft-haptic firmware   # vissza a gyári működésre
```

```bash
sudo ft-haptic status
```

Saját értékek: `sudo ft-haptic custom 0xSSAADD [0xSSAADD]`, ahol `SS` az erősség, `AA` az
„éles” összetevő, `DD` a „mély” összetevő; az első érték a lenyomáshoz, a második a
felengedéshez tartozik. Az `AA` legyen legfeljebb `0x20`, a `DD` legfeljebb `0x40`.

Ha host-click módban a firmware már nem jelzi a kattintást (a `watch --host-click`
teszt alatt a `button` 0 maradt), akkor nyomásküszöböt kell megadni:

```bash
sudo ft-haptic pressure 150
```

Az értéket a `watch` kimenetéből érdemes választani: legyen kicsit nagyobb, mint a
pressure érték, amit a gyári kattintás pillanatában látsz.

A tartós beállítás az `/etc/modprobe.d/bcm5974-haptic.conf` fájlban van, például:
`options bcm5974_haptic haptic_mode=2`.

## Eltávolítás

```bash
sudo dkms remove bcm5974-haptic/0.1 --all
```

```bash
sudo rm /etc/modprobe.d/bcm5974-haptic.conf
```

Utána indítsd újra a gépet.

## Források

- gyári meghajtó: `drivers/input/mouse/bcm5974.c` (Linux)
- Magic Trackpad 2 haptika: [nexustar/linux-hid-magicmouse](https://github.com/nexustar/linux-hid-magicmouse), [Eriskii/LinuxMagicForce](https://github.com/Eriskii/LinuxMagicForce)
