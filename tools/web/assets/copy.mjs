// SPDX-License-Identifier: Apache-2.0
// <button data-copy="ID">: copies the text of element ID (a host command) to the clipboard.
// No clipboard (old browser, denied): selects the text so Ctrl+C works.
for (const b of document.querySelectorAll("button[data-copy]")) {
  const label = b.textContent;
  b.addEventListener("click", async () => {
    const el = document.getElementById(b.dataset.copy);
    try {
      await navigator.clipboard.writeText(el.textContent.trim());
      b.textContent = "copied";
      setTimeout(() => { b.textContent = label; }, 1500);
    } catch {
      getSelection().selectAllChildren(el);
    }
  });
}
