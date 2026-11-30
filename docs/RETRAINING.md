# Retraining the model with posture labels

Goal: replace the single label `baby` with one label per posture, so the firmware
can report the posture and raise the face-down alert. How the firmware uses the
labels is described in `HOW_IT_WORKS.md`, section 5.9.

This project uses **two labels**:

| Label | Meaning |
|---|---|
| `face_up` | lying on the back, face visible |
| `face_down` | lying on the stomach, face towards the mattress |

**Side-lying.** With only two labels, every side-lying image must still get one of
them. Label it by where the face points:
- face turned up or sideways, nose and mouth clearly free → `face_up`
- rolled more than halfway towards the stomach, face towards the mattress → `face_down`

When in doubt, choose `face_down`. A false alarm is better than a missed one.

The firmware also accepts a third label, `side`, so you can add it later without
changing code.

The names must be written exactly like this, in lowercase with an underscore. The
firmware matches them as text (`BABY_LABELS` and `FACE_DOWN_LABEL` in `src/main.cpp`).

---

## Step 0. Save the current project

Before relabelling, save a snapshot so you can go back. In Edge Impulse go to
**Dashboard → Versioning → Create version**, and name it something like
"single label baby".

Your current firmware model is also saved in `model_backups/` and in git.

## Step 1. Decide which data stays

| Data | What to do |
|---|---|
| Your own photos (`face_up` session, labelled `baby`) | Relabel every box to `face_up` (step 2) |
| Roboflow Babies & Cribs (labelled `baby`, all postures mixed) | Delete it from the project, or relabel it image by image. Don't keep it as `baby` |
| Images with no baby (empty crib, blankets, a hand) | Keep them unchanged. They teach the model what isn't a baby |
| Datasets with posture labels (e.g. VTAR) | Convert with `prep_dataset.py` (step 4) |

Why not keep the `baby` boxes? The model would learn a fourth class, "baby with no
posture". It would then predict it whenever it's unsure, and the firmware would
report `unknown` instead of `face_down`.

To delete one dataset quickly, filter **Data acquisition** by file name (the
Roboflow files start with `Babies_-_Cribs`), select all, and delete.

## Step 2. Relabel the existing face-up photos

In **Data acquisition**, open each sample, click its box, change the label to
`face_up` and save.

With around 150 photos this is tedious but quick. If Studio offers a bulk rename
of the label, use it instead. Afterwards, check that the label list in
**Data acquisition** no longer contains `baby`.

If that's too slow, there's another route: export the dataset
(**Dashboard → Export data**, Edge Impulse format), rename the labels in the
`bounding_boxes.labels` / `info.labels` file with a small script, delete the
samples, and upload them again. Ask Claude for the script if you go this way.

## Step 3. Collect the new postures

Flash the current firmware and collect sessions with the doll. One session per
situation lets you see later where the model struggles:

```bash
python tools/collect.py --url http://<ip> --session face_down_day
python tools/collect.py --url http://<ip> --session face_down_ir_night --interval 5
python tools/collect.py --url http://<ip> --session face_down_blanket
python tools/collect.py --url http://<ip> --session face_down_rolled     # on the side, rolled towards the stomach
python tools/collect.py --url http://<ip> --session face_up_side         # on the side, face free
python tools/collect.py --url http://<ip> --session face_up_ir_night     # if you don't have IR face-up yet
```

What makes a good dataset:

- **Balance.** Roughly as many `face_down` images as `face_up`. Aim for at least 150–200 per posture.
- **Variety beats quantity.** Move the doll to different places in the crib, turn
  its head left and right, change the light, add and remove blankets. Keep
  `--min-diff` above 0 so `collect.py` skips nearly identical frames.
- **Hard cases.** Face down with the head turned to one side (the face is partly
  visible: still `face_down`), half covered by a blanket, in IR darkness.
- **The transition.** A few images of the doll halfway between postures. Label
  them by the posture they are closest to.
- **Empty crib.** Some new empty-crib images, no boxes, in the same lighting.

## Step 4. (Optional) Add a public posture dataset

If you download a Roboflow dataset with posture labels as **COCO JSON**:

```bash
python tools/prep_dataset.py --source downloads/vtar-baby \
    --map prone=face_down --map suspine=face_up --map supine=face_up \
    --keep face_up --keep face_down \
    --out data/edge_impulse_posture
```

The script prints the labels it found in the source. Check them, because names
differ between datasets. Labels that aren't kept are dropped: `lay` (doesn't say how
the baby lies) and `sideways` (doesn't say where the face points, so it can't be
sorted into your two labels). Then upload:

```bash
edge-impulse-uploader --category training data/edge_impulse_posture/training/*
edge-impulse-uploader --category testing  data/edge_impulse_posture/testing/*
```

Public datasets show real babies from many angles. Your own images show your crib
and your camera. Your own images matter more, so don't let public data outnumber
them by a lot.

## Step 5. Upload and label the new photos

```bash
edge-impulse-uploader --category split data/raw/face_down_day/*.png
edge-impulse-uploader --category split data/raw/face_down_rolled/*.png
```

Then in **Labeling queue**:

- Turn on **Label suggestions → Track objects between frames**. After the first
  box in a session, it carries the box to the next images.
- **Check the label on every image**, not only the box. When the doll changes
  posture within a session, the suggestion keeps the old label. This is the most
  common labelling mistake, and it directly teaches the model the wrong posture.
- One tight box around the whole body. FOMO uses the centre of the box.

## Step 6. Check the train/test split

In **Data acquisition**, look at the totals per label. **Both** training and
testing need images of every posture. If testing has (almost) no `face_down`
images, you can't measure how well the alert works. Use **Perform train/test
split** on the Dashboard if needed. Aim for about 80/20.

## Step 7. Retrain

1. **Impulse design:** keep it as it is: Image data 96×96, **Squash**, Image
   block in **Grayscale**, Object detection (FOMO). The firmware checks the
   resize mode at build time. If you change the input size, it adapts by itself.
2. **Image** → **Generate features**. The features must be recomputed for the
   new samples.
3. **Object detection** → **Train**. The defaults are a good start. If face down
   and face up get confused, train for more epochs (e.g. 60–100) before
   changing anything else.

## Step 8. Judge the model by the face-down results

After training, look at the **confusion matrix** and the **F1 score per label**,
then run **Model testing → Classify all**. Overall accuracy isn't the number to
watch. What matters is:

- **face_down recall:** of all the face-down test images, how many were found as
  `face_down`? A miss means a missed alert. This number matters most.
- **face_up → face_down confusion:** how often a face-up baby is called face down.
  That causes false alarms. A few are tolerable, because the firmware needs 2
  frames in a row before alerting.

In **Model testing**, open the face-down images the model got wrong. They show you
what to collect more of (e.g. "all misses are IR + blanket").

## Step 9. Deploy

**Deployment → Arduino library**, then install it as described in
`HOW_IT_WORKS.md` section 6:

```bash
mv lib/thetygerpotatto-project-1_inferencing model_backups/thetygerpotatto-project-1_inferencing_$(date +%F)
unzip -q ~/Downloads/ei-thetygerpotatto-project-1-arduino-*.zip -d lib/
pio run -t clean && pio run -t upload -t monitor
```

At boot the serial log lists the model's labels. You should see
`labels: face_down face_up`, with **no** warning about a missing `face_down`
label. (Edge Impulse sorts labels alphabetically. The order doesn't matter.)

If you trained in a **new** Edge Impulse project instead of this one, the library
folder name changes. Update the `#include` in `src/main.cpp` and the two
`-I lib/...` lines in `platformio.ini`.

## Step 10. Test it on the real crib

1. Open `http://<ip>/` and press **Enable alarm sound**.
2. Put the doll face up and wait. The posture should read `face_up`, with no banner.
3. Turn it face down. Within 2–3 frames the red **BABY FACE DOWN** banner should
   appear and beep.
4. Turn it back. The banner should disappear after 3 frames.
5. Repeat at night with IR, with a blanket, and in different places in the crib.
6. Watch `posture_conf` on `/status`. Values that often sit around 0.5–0.6 mean the
   model is unsure between two postures, and that situation needs more images.

Tuning in `src/main.cpp` if needed:

| Problem | Change |
|---|---|
| False face-down alarms | `FACE_DOWN_ALERT_FRAMES` 2 → 3, and add images of that situation |
| Alert is too slow | `FACE_DOWN_ALERT_FRAMES` 2 → 1 (more false alarms) |
| Alert flickers off while still face down | `FACE_DOWN_CLEAR_FRAMES` 3 → 4 or 5 |
| Face down simply not recognised | More face-down images in that condition, then retrain. Thresholds won't fix it |

> Even a well-trained model will sometimes miss a face-down baby. This alert is an
> extra, not a safety device.
