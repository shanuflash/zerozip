"""Makes the installer's wizard images (the ZeroZip logo on a transparent background, so they
work in both light and dark mode). Needs Pillow:
    python installer/make_wizard_images.py
The sizes are the ones Inno Setup 6.7 picks between at 100% to 250% display scaling."""
import os, sys
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "assets"))
import make_icon

SMALL = [58, 77, 97, 116, 124, 143, 159]                       # square, WizardSmallImageFile
BIG = [(202, 386), (269, 515), (336, 643), (403, 772), (430, 824), (498, 953), (534, 1022)]  # WizardImageFile
SRC = 1280                                                      # the logo is drawn once, big, then scaled down


def main():
    raw = make_icon.render(SRC // 2, 3)                         # 640 px, 3x3 supersampled
    logo = Image.frombytes("RGBA", (SRC // 2, SRC // 2), raw).resize((SRC, SRC), Image.LANCZOS)
    for s in SMALL:
        # trim the icon's empty margin so the logo fills the small image
        m = int(SRC * 0.06)
        crop = logo.crop((m, m, SRC - m, SRC - m))
        crop.resize((s, s), Image.LANCZOS).save(os.path.join(HERE, "wizard-small-%d.png" % s), optimize=True)
    for w, h in BIG:
        img = Image.new("RGBA", (w, h), (0, 0, 0, 0))
        c = int(w * 0.84)
        mark = logo.resize((c, c), Image.LANCZOS)
        img.alpha_composite(mark, ((w - c) // 2, int(h * 0.36 - c / 2)))
        img.save(os.path.join(HERE, "wizard-%dx%d.png" % (w, h)), optimize=True)


if __name__ == "__main__":
    main()
