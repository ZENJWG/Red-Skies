"""Imported before PyTorch on the private runtime: PyTorch's CUDA libraries come as nvidia-* packages
(ai/nvidia/<library>/bin...) that PyTorch looks for only beside a regular site-packages folder. Their folders are added to
the DLL search path, so the CUDA build loads."""
import os
import sys
from pathlib import Path

for entry in sys.path:
    root = Path(entry) / 'nvidia'
    if root.is_dir():
        # each folder holding DLLs (cudnn/bin, cu13/bin/x86_64...)
        for folder in sorted({dll.parent for dll in root.rglob('*.dll')}):
            os.add_dll_directory(str(folder))
            os.environ['PATH'] = str(folder) + os.pathsep + os.environ.get('PATH', '')
