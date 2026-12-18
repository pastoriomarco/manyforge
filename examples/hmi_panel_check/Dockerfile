FROM python:3.12-slim
RUN apt-get update && apt-get install -y --no-install-recommends openssl \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /app
COPY server.py index.html check.js check.css summarize.py ./
# mount ./certs and ./results as volumes to keep them across container restarts
CMD ["python", "server.py"]
