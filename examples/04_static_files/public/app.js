const button = document.querySelector("#load-info");
const result = document.querySelector("#api-result");

button.addEventListener("click", async () => {
  button.disabled = true;
  result.textContent = "Loading…";
  try {
    const response = await fetch("/api/info", { headers: { Accept: "application/json" } });
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    result.textContent = JSON.stringify(await response.json(), null, 2);
  } catch (error) {
    result.textContent = `Could not load the API response: ${error.message}`;
  } finally {
    button.disabled = false;
  }
});
