"""Space palette and a resolution-independent ringed-planet masthead."""
import math
import tkinter as tk
from tkinter import ttk


INSTALLER_NAME = "HCE+PC-Saturn"


COLORS = {
    "space": "#080f1c", "panel": "#101d30", "field": "#0b1627",
    "edge": "#2c4058", "text": "#e8eff8", "muted": "#a2b3c9",
    "quiet": "#8193ac", "accent": "#80e6d7", "gold": "#edc58e",
}


def apply_theme(window):
    style = ttk.Style(window)
    style.theme_use("clam")
    window.configure(background=COLORS["space"])
    style.configure(".", background=COLORS["space"], foreground=COLORS["text"],
                    font=("Segoe UI", 10), bordercolor=COLORS["edge"],
                    lightcolor=COLORS["edge"], darkcolor=COLORS["edge"])
    style.configure("TFrame", background=COLORS["space"])
    style.configure("TLabel", background=COLORS["space"])
    style.configure("Muted.TLabel", foreground=COLORS["muted"])
    style.configure("Quiet.TLabel", foreground=COLORS["quiet"], font=("Segoe UI", 9))
    style.configure("Status.TLabel", foreground=COLORS["accent"], font=("Segoe UI", 11, "bold"))
    style.configure("TLabelframe", background=COLORS["panel"], borderwidth=1, relief="solid")
    style.configure("TLabelframe.Label", background=COLORS["space"], foreground=COLORS["gold"],
                    font=("Segoe UI", 10, "bold"))
    style.configure("Panel.TLabel", background=COLORS["panel"], foreground=COLORS["muted"])
    style.configure("TEntry", fieldbackground=COLORS["field"], foreground=COLORS["text"],
                    padding=8, insertcolor=COLORS["accent"], selectbackground="#285463")
    style.map("TEntry", fieldbackground=[("disabled", "#142237")],
              foreground=[("disabled", COLORS["muted"])],
              bordercolor=[("focus", COLORS["accent"])])
    style.configure("TButton", background="#1a2d46", foreground=COLORS["text"],
                    padding=(14, 9), borderwidth=1, focusthickness=2, focuscolor=COLORS["accent"])
    style.map("TButton", background=[("disabled", "#142237"), ("pressed", "#284561"), ("active", "#243c58")],
              foreground=[("disabled", COLORS["quiet"])], bordercolor=[("focus", COLORS["accent"])])
    style.configure("Primary.TButton", background=COLORS["accent"], foreground=COLORS["space"],
                    font=("Segoe UI", 10, "bold"))
    style.map("Primary.TButton", background=[("disabled", "#142237"), ("pressed", "#57b7ac"), ("active", "#a6f4e8")],
              foreground=[("disabled", COLORS["quiet"]), ("!disabled", COLORS["space"])])
    style.configure("Horizontal.TProgressbar", background=COLORS["accent"],
                    troughcolor=COLORS["field"], borderwidth=0, thickness=5)
    style.configure("Treeview", background=COLORS["field"], fieldbackground=COLORS["field"],
                    foreground=COLORS["text"], rowheight=29, borderwidth=1)
    style.map("Treeview", background=[("selected", "#264d61")], foreground=[("selected", "#ffffff")])
    style.configure("Treeview.Heading", background="#17283f", foreground=COLORS["muted"],
                    font=("Segoe UI", 9, "bold"), padding=(10, 9), relief="flat")
    style.map("Treeview.Heading", background=[("active", "#223b55")])
    style.configure("Vertical.TScrollbar", background="#2c435d", troughcolor=COLORS["field"],
                    arrowcolor=COLORS["muted"], borderwidth=0)
    return style


class SpaceHeader(tk.Canvas):
    def __init__(self, parent):
        super().__init__(parent, height=160, background=COLORS["space"],
                         highlightthickness=0, borderwidth=0, takefocus=False)
        self.bind("<Configure>", self.redraw)

    def redraw(self, event):
        width, height = event.width, event.height
        self.delete("all")
        for x, y, size in ((.02,.13,1),(.19,.02,1),(.41,.18,1),(.54,.07,2),(.62,.73,1),
                           (.74,.08,1),(.97,.19,1),(.91,.87,1),(.48,.83,1),(.66,.34,1),(.99,.63,2)):
            px, py = x*width, y*height
            self.create_oval(px, py, px+size, py+size, fill="#7086a5", outline="")
        cx, cy, radius = width-132, height*.46, 44
        tilt = -.32

        def orbit(start, stop, rx, ry, color, line_width):
            points = []
            for i in range(65):
                angle = start+(stop-start)*i/64
                x, y = rx*math.cos(angle), ry*math.sin(angle)
                points.extend((cx+x*math.cos(tilt)-y*math.sin(tilt),
                               cy+x*math.sin(tilt)+y*math.cos(tilt)))
            self.create_line(*points, fill=color, width=line_width, smooth=True)

        for start, stop in ((math.pi, 2*math.pi),):
            orbit(start, stop, 112, 27, "#23394b", 13)
            orbit(start, stop, 108, 25, "#8e937d", 5)
            orbit(start, stop, 101, 23, COLORS["gold"], 2)
        self.create_oval(cx-radius-4, cy-radius-4, cx+radius+4, cy+radius+4,
                         fill="#1b3040", outline="")
        self.create_oval(cx-radius, cy-radius, cx+radius, cy+radius,
                         fill="#bb9770", outline="#edc58e", width=1)
        for band, color in ((-27,"#c9a77d"),(-17,"#d5b88f"),(-7,"#c4a17a"),(3,"#ac8b6c"),(13,"#a08265")):
            extent = math.sqrt(max(0, radius*radius-band*band))
            self.create_line(cx-extent+2, cy+band, cx+extent-2, cy+band,
                             fill=color, width=7)
        self.create_arc(cx-radius,cy-radius,cx+radius,cy+radius,start=95,extent=170,
                        style="arc",outline="#eed6ab",width=2)
        orbit(0, math.pi, 112, 27, "#23394b", 13)
        orbit(0, math.pi, 108, 25, "#bdac87", 5)
        orbit(0, math.pi, 101, 23, "#f4dbac", 2)
        orbit(0, math.pi, 116, 29, COLORS["accent"], 1)
        self.create_text(0, 20, anchor="w", text="SEGA SATURN  /  LOCAL MULTIPLAYER",
                         fill=COLORS["accent"], font=("Segoe UI", 9, "bold"))
        self.create_text(0, 57, anchor="w", text=INSTALLER_NAME,
                         fill=COLORS["text"], font=("Segoe UI", 28, "bold"))
        self.create_text(1, 94, anchor="w", text="Your game files. A new orbit.",
                         fill=COLORS["muted"], font=("Segoe UI", 12))
        self.create_text(1, 124, anchor="w", text="19 MAPS     ·     4 ACTOR SLOTS     ·     2 LOCAL PLAYERS",
                         fill=COLORS["quiet"], font=("Segoe UI", 9))
        self.create_line(0, height-2, width, height-2, fill=COLORS["edge"])
