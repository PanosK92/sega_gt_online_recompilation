"""Register an authored diffuse image to an original Xbox texture's UV layout."""
import numpy as np
from PIL import Image
from scipy.ndimage import gaussian_filter, map_coordinates


def luminance(image):
    return np.asarray(image.convert("L"), dtype=np.float32)


def register_rgb(original, authored, size):
    # Match normalized local contrast so lighting changes do not pull a frame
    # or a ledge toward a brightly lit part of the generated image.
    fit = tuple(min(192, max(64, n)) for n in original.size)
    def features(image):
        gray = luminance(image.resize(fit, Image.Resampling.LANCZOS))
        centered = gray - gaussian_filter(gray, 4)
        return centered / np.sqrt(gaussian_filter(centered ** 2, 4) + 100)

    target, sample = features(original), features(authored)
    gy, gx = np.gradient(sample)
    y, x = np.indices(target.shape, dtype=np.float32)
    dx, dy = np.zeros_like(x), np.zeros_like(y)
    for radius in (6, 4, 2):
        for iteration in range(8):
            coords = (y + dy, x + dx)
            observed, ix, iy = (map_coordinates(field, coords, order=1, mode="nearest")
                                for field in (sample, gx, gy))
            difference = target - observed
            aa = gaussian_filter(ix * ix, radius) + .012
            bb = gaussian_filter(ix * iy, radius)
            cc = gaussian_filter(iy * iy, radius) + .012
            u = gaussian_filter(ix * difference, radius)
            v = gaussian_filter(iy * difference, radius)
            determinant = aa * cc - bb * bb
            dx += np.clip((u * cc - v * bb) / determinant, -.8, .8)
            dy += np.clip((v * aa - u * bb) / determinant, -.8, .8)
            dx = gaussian_filter(np.clip(dx, -fit[0] * .12, fit[0] * .12), 1)
            dy = gaussian_filter(np.clip(dy, -fit[1] * .12, fit[1] * .12), 1)

    w, h = size
    y, x = np.indices((h, w), dtype=np.float32)
    positions = []
    for grid, flow, extent, reference, output in (
            (y, dy, authored.height, fit[1], h), (x, dx, authored.width, fit[0], w)):
        offset = np.asarray(Image.fromarray(flow).resize(size, Image.Resampling.BICUBIC))
        positions.append(((grid + .5) / output + offset / reference) * extent - .5)
    rgb = np.asarray(authored.convert("RGB"), dtype=np.float32)
    return np.stack([map_coordinates(rgb[:, :, ch], positions, order=1, mode="nearest")
                     for ch in range(3)], axis=2)


def register_detail(original, authored, size):
    w, h = size
    registered = register_rgb(original, authored, size)
    base = np.asarray(original.convert("RGB").resize(size, Image.Resampling.BICUBIC), dtype=np.float32)
    radius = max(3, w / original.width, h / original.height)
    blurred = gaussian_filter(registered, (radius, radius, 0))
    agreement = np.exp(-np.mean(abs(blurred - base), axis=2) / 52)
    detail = (registered - blurred) * agreement[:, :, None]
    return base, detail
