// Triangle demo view: three circles on a line, no text.
//
//   Left ---------- Speaker ---------- Right
//
// The Speaker circle slides along the line with the board's position t
// (0 = at Left, 1 = at Right). Halfway, all three circles are the same size.
// Moving toward a side grows that side's circle and shrinks the other one.
//
// Reads the Speaker board's "DEMO {json}" lines over USB serial (plug the
// Speaker into this computer; close triangle_demo.py first, only one program
// can hold the port). The board is found automatically among the USB serial
// ports. Full screen. Keys: UP / RIGHT / + louder, DOWN / LEFT / - quieter (5% steps),
// Esc quits.

import processing.serial.*;
import java.awt.GraphicsDevice;
import java.awt.GraphicsEnvironment;

final float BASE = 0.10;      // circle diameter at the middle, as a fraction of the width (shrinks if the window is short)
final float LOGO_W = 0.33;    // MEAT logo width, as a fraction of the window width
final float LOGO_MAX_H = 0.18; // ...but never taller than this fraction of the height
final float PAD = 0.04;       // gap kept between the biggest circle and the window edge, as a fraction of the shorter side
final float GROWTH = 2.5;     // a side's circle is GROWTH x bigger at its end (and 1/GROWTH at the far end)
final float FOLLOW = 0.15;    // per-frame easing of the drawn position toward the board's

PShape logo;  // data/meat.svg: the MEAT logo, black on white
Serial port;
String[] candidates = {};
int candidate = -1;
int openedAt = 0, lastDataAt = -100000;
String pending = "";

float t = 0.5, shownT = 0.5;  // board position, and the eased one that is drawn
boolean sounding = false;
float presence = 0;          // 0..1, fades the Speaker circle when there is no reading
int volume = -1;             // last volume the board reported, in percent

// Full screen on the extended display (the first one that isn't the main screen);
// on the main screen if there is only one. DEMO_DISPLAY=1, 2, ... picks one by number.
void settings() {
  int display = chooseDisplay();
  fullScreen(display);  // Esc quits (Processing's default)
  pixelDensity(displayDensity(display));
  smooth(8);
}

int chooseDisplay() {
  GraphicsDevice[] screens = GraphicsEnvironment.getLocalGraphicsEnvironment().getScreenDevices();
  String chosen = System.getenv("DEMO_DISPLAY");
  if (chosen != null && chosen.matches("[0-9]+")) return constrain(int(chosen), 1, screens.length);
  GraphicsDevice main = GraphicsEnvironment.getLocalGraphicsEnvironment().getDefaultScreenDevice();
  for (int i = 0; i < screens.length; i++)
    if (screens[i] != main) return i + 1;  // Processing numbers displays from 1
  return 1;
}

void setup() {
  noCursor();
  logo = loadShape("meat.svg");
}

void draw() {
  findBoard();
  readBoard();

  shownT += (t - shownT) * FOLLOW;
  presence += ((sounding ? 1 : 0) - presence) * 0.1;

  background(255);
  // MEAT logo, bottom center, with breathing room: the gap below it is 25% of its height.
  float logoW = min(width * LOGO_W, height * LOGO_MAX_H * logo.width / logo.height);
  float logoH = logoW * logo.height / logo.width;
  float logoGap = logoH * 0.25;
  float circlesH = height - logoH - 2 * logoGap;  // the circles live above the logo's band

  // Size everything from the biggest a circle can get (GROWTH x base), so no circle
  // ever touches the edge or the logo: it fits the height, and the line ends sit far enough in.
  float pad = min(width, circlesH) * PAD;
  float base = max(1, min(width * BASE, (circlesH - 2 * pad) / GROWTH, (width - 2 * pad) / (2 * GROWTH + 1)));
  float margin = pad + base * GROWTH / 2;
  float y = circlesH / 2.0;
  float xL = margin, xR = width - margin;
  float xS = lerp(xL, xR, shownT);
  // Halfway (t = 0.5) both are 1x; at Left, Left is GROWTH x and Right 1/GROWTH x.
  float dL = base * pow(GROWTH, 1 - 2 * shownT);
  float dR = base * pow(GROWTH, 2 * shownT - 1);

  // Black outlines, no fill. The Speaker fades to grey when there is no reading.
  noFill();
  strokeWeight(2);
  stroke(0);
  // The line runs between the circles' edges, so it does not show inside them.
  segment(xL + dL / 2, xS - base / 2, y);
  segment(xS + base / 2, xR - dR / 2, y);
  ellipse(xL, y, dL, dL);
  ellipse(xR, y, dR, dR);
  stroke(0, 50 + 205 * presence);
  ellipse(xS, y, base, base);

  shape(logo, (width - logoW) / 2, height - logoGap - logoH, logoW, logoH);
}

void segment(float x0, float x1, float y) {
  if (x1 > x0) line(x0, y, x1, y);
}

// ---- volume ----

void keyPressed() {
  int step = 0;
  if (key == CODED && (keyCode == UP || keyCode == RIGHT)) step = 5;
  if (key == CODED && (keyCode == DOWN || keyCode == LEFT)) step = -5;
  if (key == '+' || key == '=') step = 5;
  if (key == '-' || key == '_') step = -5;
  if (step == 0 || port == null || volume < 0) return;
  volume = constrain(volume + step, 0, 100);
  port.write("V" + volume + "\n");
}

// ---- serial ----

// Try each USB serial port in turn until one sends DEMO lines.
void findBoard() {
  if (port != null && millis() - lastDataAt < 2000) return;   // connected and talking
  if (port != null && millis() - openedAt < 2500) return;     // give a fresh port time
  if (port != null) { port.stop(); port = null; }
  if (candidate + 1 >= candidates.length) {
    ArrayList<String> found = new ArrayList<String>();
    for (String name : Serial.list())
      if (name.contains("cu.usbserial") || name.contains("cu.usbmodem") || name.contains("cu.SLAB")
          || name.contains("ttyUSB") || name.startsWith("COM")) found.add(name);
    candidates = found.toArray(new String[0]);
    candidate = -1;
    if (candidates.length == 0) return;
  }
  candidate++;
  try {
    port = new Serial(this, candidates[candidate], 115200);
    openedAt = millis();
    pending = "";
  } catch (Exception e) {
    port = null;
  }
}

void readBoard() {
  if (port == null) { sounding = false; return; }
  while (port.available() > 0) {
    String chunk = port.readString();
    if (chunk == null) break;
    pending += chunk;
    int nl;
    while ((nl = pending.indexOf('\n')) >= 0) {
      String line = pending.substring(0, nl).trim();
      pending = pending.substring(nl + 1);
      if (line.startsWith("DEMO {")) parseLine(line);
    }
    if (pending.length() > 4000) pending = "";
  }
  if (millis() - lastDataAt > 1000) sounding = false;
}

// The board writes unknown numbers as nan/inf, which JSON parsers reject, so pick fields by hand.
void parseLine(String line) {
  lastDataAt = millis();
  float newT = field(line, "t");
  sounding = field(line, "sounding") > 0 && !Float.isNaN(newT);
  if (sounding) t = constrain(newT, 0, 1);
  float v = field(line, "volume");
  if (!Float.isNaN(v)) volume = round(v);
}

float field(String line, String name) {
  String[] m = match(line, "\"" + name + "\":(-?[0-9.]+)");
  return m == null ? Float.NaN : float(m[1]);
}
