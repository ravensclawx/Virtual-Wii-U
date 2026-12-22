(() => {
  const frame = document.getElementById('previewFrame');
  const buttons = document.querySelectorAll('.preview-switch .seg');
  buttons.forEach((btn) => {
    btn.addEventListener('click', () => {
      const mode = btn.dataset.mode;
      if (frame) frame.dataset.layout = mode;
      buttons.forEach((b) => {
        const active = b === btn;
        b.classList.toggle('active', active);
        b.setAttribute('aria-selected', String(active));
      });
    });
  });

  const copyBtn = document.getElementById('copyHash');
  const hashCmd = document.getElementById('hashCmd');
  if (copyBtn && hashCmd) {
    copyBtn.addEventListener('click', async () => {
      try {
        await navigator.clipboard.writeText(hashCmd.textContent.trim());
        copyBtn.textContent = 'Copied';
        setTimeout(() => { copyBtn.textContent = 'Copy command'; }, 1800);
      } catch {
        copyBtn.textContent = 'Select & copy';
      }
    });
  }
})();
