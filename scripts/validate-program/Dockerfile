FROM python:3.12-slim
RUN pip install --no-cache-dir --root-user-action=ignore pyyaml==6.0.2 rfc8785==0.1.4
ENTRYPOINT ["python3", "-I", "/tool/validate_program.py"]
